/* vm.c -- Sv39 ページング (riscv64)
 *
 * ページングは「プログラムから見える住所 (仮想アドレス)」と
 * 「実際のメモリの住所 (物理アドレス)」の対応表 (ページテーブル)
 * を CPU に渡し、アクセスのたびに変換させる仕組み。対応表に
 * 無い住所や、許可のない操作 (書けない場所への書き込みなど) は
 * ページフォルトになり、トラップとして OS に届く。これが
 * メモリ保護の土台。
 *
 * Sv39 の仮想アドレス (39 ビット) の内訳:
 *   [ VPN2 (9) | VPN1 (9) | VPN0 (9) | offset (12) ]
 * ページテーブルは 3 段で、各段は 512 個のエントリ (PTE) を持つ。
 * 途中の段で「葉 (leaf)」のエントリにすると、その段の大きさの
 * ページになる: VPN0 の段 = 4KB、VPN1 の段 = 2MB (megapage)、
 * VPN2 の段 = 1GB (gigapage)。
 *
 * ここでは最小形として、一番上の段だけで完結させる:
 *   エントリ 0: 仮想 0x00000000 → 物理 0x00000000 (1GB、デバイス領域。
 *               UART 0x10000000 を含む。読み書きのみ、実行は禁止)
 *   エントリ 2: 仮想 0x80000000 → 物理 0x80000000 (1GB、RAM。
 *               カーネル自身が住む。読み書き実行可)
 * 仮想 = 物理なので「恒等マッピング」。他のエントリは無効のまま
 * (値 0) で、そこへのアクセスはフォルトになる。
 * gigapage は Sv39 の仕様の一部で、Linux が動くクラスのボード
 * (安いものを含む) ではすべて使える (doc の計画案を参照)。
 *
 * PTE の中身: 上位に物理ページ番号 (物理アドレス >> 12)、
 * 下位 10 ビットに旗: V(1) 有効、R(2) 読み可、W(4) 書き可、
 * X(8) 実行可、U(16) ユーザー可、G(32)、A(64) アクセス済み、
 * D(128) 書き込み済み。A/D は CPU が自動で立てる機種もあるが、
 * ここでは最初から立てておく (立てないとフォルトする実装がある)。
 */

#include <stdint.h>
#include "vm.h"
#include "mem.h"
#include "page.h"
#include "uart.h"
#include "klog.h"

#define PTE_V (1ULL << 0)
#define PTE_R (1ULL << 1)
#define PTE_W (1ULL << 2)
#define PTE_X (1ULL << 3)
#define PTE_U (1ULL << 4)
#define PTE_A (1ULL << 6)
#define PTE_D (1ULL << 7)

/* 一番上の段のページテーブル。4KB 整列が必須 (住所の下位 12
 * ビットが 0 でないと satp に登録できない)。 */
static uint64_t root_table[512] __attribute__((aligned(4096)));

/* ユーザー領域用の中段テーブル (root のエントリ 1 の先)。
 * エントリ 0/1/2 はコード / データ / スタックの下段テーブルへの
 * ポインタ (中身は 4KB ページの葉)。大きなエントリ番号側には
 * ボード固有のデバイス割り当ても入る (vm_map_device)。 */
static uint64_t user_l1_table[512] __attribute__((aligned(4096)));

/* 下段 (4KB ページ用) テーブルの置き場所。ユーザー領域は
 * VA の並びが固定なので、必要になるのはコード / データ /
 * スタック / mmap 領域の下段テーブルだけ。枚数はボードが
 * 決める (board.h の BOARD_PT_POOL_TABLES。1 枚で VA 2MB 分、
 * virt は 4 + mmap 8 = 12 枚、K210 は 3 + mmap 2 = 5 枚)。
 * exec のたびに中身を書き換えて使い回す */
#define PT_POOL_TABLES BOARD_PT_POOL_TABLES
static uint64_t pt_pool[PT_POOL_TABLES][512] __attribute__((aligned(4096)));
static int pt_pool_used = 0;

static uint64_t *pt_new_table(void)
{
    uint64_t *t;
    if (pt_pool_used >= PT_POOL_TABLES) {
        return 0;
    }
    t = pt_pool[pt_pool_used++];
    memset(t, 0, 512 * sizeof(uint64_t));
    return t;
}

static uint64_t make_leaf_pte(uint64_t pa, uint64_t flags);

/* --- 段ごとのページ台帳 (exec 多段化) --------------------------------
 * 物理メモリは「段ごとに固定の領域セット」ではなく、プール
 * (page.c) からページ単位で借りて台帳に記録する形になった。
 * ページ表への反映は vm_apply_pages が台帳どおりに下段テーブルを
 * 書き換えることで行う (段の切り替え = 書き換え + TLB flush)。
 * ページ表自体は全段で共有の 1 組で、同時に表に出ているのは
 * 現在の段だけ (走るプログラムは常に最上段の 1 つ)。 */

#define USER_CODE_FLAGS  (PTE_V | PTE_R | PTE_X | PTE_U | PTE_A | PTE_D)
#define USER_DATA_FLAGS  (PTE_V | PTE_R | PTE_W | PTE_U | PTE_A | PTE_D)
/* スタックの旗はデータと同じ (読み書き可・実行不可) */

static struct user_pages levels[VM_LEVELS];  /* exec の段 + ジョブの段 */
static int cur_level = 0;  /* ページ表に今出ている段 */

/* --- 匿名 mmap の割り当て表 (doc/heap-design.md 段1) --------------
 * ヒープ供給の口は匿名 mmap 一本。段ごとに最大
 * MMAP_MAX_PER_LEVEL 件の割り当てを持ち、各件は VA・物理
 * ページ列の先頭・ページ数だけを持つ (物理ページは連続確保
 * なので、列の中身は先頭 + ずらしで分かる)。va = 0 が空き。
 * exec の子は空の表で始まり、親の表は凍結されたまま残る。
 * 終了時の解放は vm_pages_release に相乗りする */
struct mmap_entry {
    uint64_t va;      /* 割り当て開始 VA (0 = 空き) */
    uint64_t pa;      /* 物理ページ列の先頭 */
    uint64_t npages;  /* ページ数 */
};
static struct mmap_entry mmap_tables[VM_LEVELS][MMAP_MAX_PER_LEVEL];

/* 段の割り当て表の中で va を含む件を探し、物理アドレスに
 * 訳す (無ければ 0)。syscall バッファの範囲確認用 */
static uint64_t mmap_va_to_pa(int level, uint64_t va)
{
    int i;
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        const struct mmap_entry *e = &mmap_tables[level][i];
        if (e->va != 0 && va >= e->va &&
            va < e->va + e->npages * 4096) {
            return e->pa + (va - e->va);
        }
    }
    return 0;
}

/* ユーザー領域の 4KB ページ 1 枚分の PTE を書く (pa = 0 なら
 * 無効化)。下段テーブルが無ければプールから作る。ボード固有の
 * デバイス割り当て (中段の葉) の場所は触らない */
static void set_user_pte(uint64_t va, uint64_t pa, uint64_t flags)
{
    uint64_t vpn1 = (va >> 21) & 0x1FF;
    uint64_t vpn0 = (va >> 12) & 0x1FF;
    uint64_t l1_pte = user_l1_table[vpn1];
    uint64_t *l0;

    if (l1_pte & (PTE_R | PTE_W | PTE_X)) {
        return;  /* メガページの葉 = デバイス割り当ての場所 */
    }
    if (l1_pte & PTE_V) {
        l0 = (uint64_t *)((l1_pte >> 10) << 12);
    } else {
        l0 = pt_new_table();
        if (l0 == 0) {
            return;
        }
        user_l1_table[vpn1] = ((uint64_t)l0 >> 12 << 10) | PTE_V;
    }
    l0[vpn0] = pa != 0 ? make_leaf_pte(pa, flags) : 0;
}

struct user_pages *vm_pages(int level)
{
    return &levels[level];
}

/* 台帳のページを全部プールへ返して台帳を空にする。
 * ページ表の方は次の vm_apply_pages で書き換わるので、
 * ここでは触らない (返した直後にユーザーモードへ降りない
 * 前提で、呼び出し側が exec / 終了の区切りで使う) */
void vm_pages_release(int level)
{
    struct user_pages *up = &levels[level];
    uint64_t i;

    for (i = 0; i < USER_CODE_PAGES; i++) {
        if (up->code[i] != 0) {
            page_free(up->code[i]);
            up->code[i] = 0;
        }
    }
    for (i = 0; i < USER_DATA_PAGES; i++) {
        if (up->data[i] != 0) {
            page_free(up->data[i]);
            up->data[i] = 0;
        }
    }
    for (i = 0; i < USER_STACK_PAGES; i++) {
        if (up->stack[i] != 0) {
            page_free(up->stack[i]);
            up->stack[i] = 0;
        }
    }
    /* 匿名 mmap の割り当ても全部返す (終了・exec・job 終了・
     * job_kill の後始末は全部ここを通る)。ページ表の方は
     * 次の vm_apply_pages が mmap 領域を書き直すので触らない */
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        struct mmap_entry *e = &mmap_tables[level][i];
        if (e->va != 0) {
            page_free_run(e->pa, e->npages);
            e->va = 0;
            e->pa = 0;
            e->npages = 0;
        }
    }
}

/* 台帳をページ表へ反映して、その段を「現在」にする */
void vm_apply_pages(int level)
{
    struct user_pages *up = &levels[level];
    uint64_t i;

    cur_level = level;
    for (i = 0; i < USER_CODE_PAGES; i++) {
        set_user_pte(USER_CODE_VA + i * 4096, up->code[i],
                     USER_CODE_FLAGS);
    }
    for (i = 0; i < USER_DATA_PAGES; i++) {
        set_user_pte(USER_DATA_VA + i * 4096, up->data[i],
                     USER_DATA_FLAGS);
    }
    for (i = 0; i < USER_STACK_PAGES; i++) {
        set_user_pte(USER_STACK_VA + i * 4096, up->stack[i],
                     USER_DATA_FLAGS);
    }
    /* mmap 領域は、まず全ページを無効にしてからこの段の
     * 割り当て分だけ写す。前の段の割り当てが残らないように
     * する (台帳の3領域と同じく、毎回全部書き直す形) */
    for (i = 0; i < USER_MMAP_PAGES; i++) {
        set_user_pte(USER_MMAP_VA + i * 4096, 0, USER_DATA_FLAGS);
    }
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        const struct mmap_entry *e = &mmap_tables[level][i];
        uint64_t j;
        if (e->va == 0) {
            continue;
        }
        for (j = 0; j < e->npages; j++) {
            set_user_pte(e->va + j * 4096, e->pa + j * 4096,
                         USER_DATA_FLAGS);
        }
    }
    BOARD_SFENCE_VMA();
}

uint64_t vm_pages_va_to_pa(const struct user_pages *up, uint64_t va)
{
    uint64_t pa;

    if (va >= USER_CODE_VA && va < USER_CODE_VA + BOARD_CODE_SIZE) {
        pa = up->code[(va - USER_CODE_VA) / 4096];
        return pa != 0 ? pa + (va & 4095) : 0;
    }
    if (va >= USER_DATA_VA && va < USER_DATA_VA + BOARD_DATA_SIZE) {
        pa = up->data[(va - USER_DATA_VA) / 4096];
        return pa != 0 ? pa + (va & 4095) : 0;
    }
    if (va >= USER_STACK_VA && va < USER_STACK_TOP_VA) {
        pa = up->stack[(va - USER_STACK_VA) / 4096];
        return pa != 0 ? pa + (va & 4095) : 0;
    }
    if (va >= USER_MMAP_VA && va < USER_MMAP_VA + USER_MMAP_SIZE) {
        /* mmap の割り当て表は段ごとに持つので、台帳の
         * ポインタから段番号を逆算する (up は levels の中) */
        return mmap_va_to_pa((int)(up - levels), va);
    }
    return 0;
}

/* スタックの末尾側 nbytes 分のページを用意する。
 * 既に割り当ててあるページはそのまま使う */
int vm_stack_prepare(struct user_pages *up, uint64_t nbytes)
{
    uint64_t need = (nbytes + 4095) / 4096;
    uint64_t i;

    if (need > USER_STACK_PAGES) {
        need = USER_STACK_PAGES;
    }
    for (i = 0; i < need; i++) {
        uint64_t idx = USER_STACK_PAGES - 1 - i;
        if (up->stack[idx] == 0) {
            uint64_t pa = page_alloc();
            if (pa == 0) {
                /* プール枯渇。呼び出し側は -1 でしか知れない
                 * ので、理由はログに残す */
                kputs("vm: out of pages (stack prepare, pool free ");
                kput_dec(page_free_count());
                kputs(")\n");
                return -1;
            }
            up->stack[idx] = pa;
        }
    }
    return 0;
}

/* fault をきっかけにスタックを 1 ページ伸ばす (現在の段)。
 * スタック領域の中の未割り当てページだけが対象で、それ以外は
 * 「伸ばせない = 本物の違反」として 0 を返す */
int vm_stack_grow(uint64_t va)
{
    struct user_pages *up = &levels[cur_level];
    uint64_t idx, pa;

    if (va < USER_STACK_VA || va >= USER_STACK_TOP_VA) {
        return 0;
    }
    idx = (va - USER_STACK_VA) / 4096;
    if (up->stack[idx] != 0) {
        return 0;  /* 既に写してあるのに fault した = 違反 */
    }
    pa = page_alloc();
    if (pa == 0) {
        /* プール枯渇: 伸ばせない。このあとプログラムは
         * 保護違反として終わるので、真の理由をログに残す */
        kputs("vm: out of pages (stack grow)\n");
        return 0;
    }
    up->stack[idx] = pa;
    set_user_pte(USER_STACK_VA + idx * 4096, pa, USER_DATA_FLAGS);
    BOARD_SFENCE_VMA();  /* 無効な PTE が TLB に残っている場合に備える */
    return 1;
}

/* 匿名 mmap (syscall 24、doc/heap-design.md 段1)。
 * 現在の段の割り当て表に 1 件足し、ページ表にも写す。
 * VA は既存割り当ての隙間への first-fit で、munmap した
 * VA は再利用できる。物理ページは連続確保で、ゼロ埋め
 * 済みで渡る。失敗 (長さ 0・領域超過・flags 不正・上限
 * 超過・プール枯渇や断片化) は 0 */
uint64_t vm_mmap(uint64_t len, uint64_t flags)
{
    struct mmap_entry *table = mmap_tables[cur_level];
    uint64_t npages, va, pa;
    int i, slot = -1;

    /* flags は今は 0 のみ有効。ビット 0 は shared 用の予約で、
     * 未知のビットも含めて指定されたら失敗させる
     * (ABI を固定しつつ、意味の無い指定を黙って受けない) */
    if (flags != 0 || len == 0 || len > USER_MMAP_SIZE) {
        return 0;
    }
    npages = (len + 4095) / 4096;
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        if (table[i].va == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return 0;  /* 割り当て上限 */
    }
    /* first-fit: 候補を領域先頭から置き、既存割り当てと
     * 重なったらその後ろへずらして最初から見直す */
    va = USER_MMAP_VA;
    for (;;) {
        int moved = 0;
        if (va + npages * 4096 > USER_MMAP_VA + USER_MMAP_SIZE) {
            return 0;  /* 枠に入らない */
        }
        for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
            uint64_t eva = table[i].va;
            uint64_t eend;
            if (eva == 0) {
                continue;
            }
            eend = eva + table[i].npages * 4096;
            if (va < eend && eva < va + npages * 4096) {
                va = eend;
                moved = 1;
                break;
            }
        }
        if (!moved) {
            break;
        }
    }
    pa = page_alloc_run(npages);
    if (pa == 0) {
        /* プール枯渇か断片化。理由はログに残す
         * (vm_stack_prepare と同じ流儀) */
        kputs("vm: mmap out of pages (pool free ");
        kput_dec(page_free_count());
        kputs(")\n");
        return 0;
    }
    table[slot].va = va;
    table[slot].pa = pa;
    table[slot].npages = npages;
    for (i = 0; (uint64_t)i < npages; i++) {
        set_user_pte(va + (uint64_t)i * 4096,
                     pa + (uint64_t)i * 4096, USER_DATA_FLAGS);
    }
    BOARD_SFENCE_VMA();
    return va;
}

/* munmap (syscall 25)。領域全体の解放のみで、開始アドレスと
 * 長さ (ページ単位へ切り上げた値) が割り当てと一致する
 * ときだけ返す。部分解放は持たない */
int vm_munmap(uint64_t addr, uint64_t len)
{
    struct mmap_entry *table = mmap_tables[cur_level];
    int i;

    if (len == 0 || len > USER_MMAP_SIZE) {
        return -1;
    }
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        struct mmap_entry *e = &table[i];
        uint64_t j;
        if (e->va == 0 || e->va != addr) {
            continue;
        }
        if ((len + 4095) / 4096 != e->npages) {
            return -1;  /* 長さが割り当てと合わない */
        }
        for (j = 0; j < e->npages; j++) {
            set_user_pte(e->va + j * 4096, 0, USER_DATA_FLAGS);
        }
        BOARD_SFENCE_VMA();
        page_free_run(e->pa, e->npages);
        e->va = 0;
        e->pa = 0;
        e->npages = 0;
        return 0;
    }
    return -1;  /* その開始アドレスの割り当ては無い */
}

/* ボード固有のデバイス割り当て: pa を含む 2MB ブロックを
 * VA = PA で中段の葉にする (カーネル専用 RW)。
 * root のエントリがテーブルを指している住所でのみ使う */
void vm_map_device(uint64_t pa)
{
    uint64_t vpn2 = (pa >> 30) & 0x1FF;
    uint64_t vpn1 = (pa >> 21) & 0x1FF;
    uint64_t *l1 = (uint64_t *)((root_table[vpn2] >> 10) << 12);

    l1[vpn1] = make_leaf_pte(pa & ~0x1FFFFFULL,
                             PTE_V | PTE_R | PTE_W | PTE_A | PTE_D);
}

/* 物理アドレスと旗から「葉」の PTE を作る
 * (gigapage でも megapage でも符号化は同じ) */
static uint64_t make_leaf_pte(uint64_t pa, uint64_t flags)
{
    return ((pa >> 12) << 10) | flags;
}

static inline void w_satp(uint64_t x)
{
    asm volatile("csrw satp, %0" : : "r"(x));
}

/* 今の satp の値 (モード付き)。hart1 を起こすときに
 * 「同じページ表を使え」と渡すために読む (smp.c) */
uint64_t vm_satp_value(void)
{
    uint64_t x;
    asm volatile("csrr %0, satp" : "=r"(x));
    return x;
}

void vm_init(void)
{
    /* エントリ番号は仮想アドレスの VPN2 (>> 30) */
    root_table[0] = make_leaf_pte(0x00000000ULL,
                                  PTE_V | PTE_R | PTE_W | PTE_A | PTE_D);
    root_table[2] = make_leaf_pte(0x80000000ULL,
                                  PTE_V | PTE_R | PTE_W | PTE_X | PTE_A | PTE_D);

    /* ユーザー領域 (ステップ 4): エントリ 1 は中段テーブルへの
     * ポインタ (V のみ = 葉ではない)。中段の葉には U の旗を付け、
     * 「ユーザーモードでも触ってよい場所」をここだけに限定する。
     * カーネルのページには U が無いので、ユーザーモードからは
     * カーネルのメモリに届かない。 */
    root_table[1] = ((uint64_t)user_l1_table >> 12 << 10) | PTE_V;
    vm_apply_pages(0);  /* 最初は段 0 の空の台帳 = ユーザー領域は空 */
#if BOARD_FEATURE_VM_HOOK
    board_vm_hook();  /* ボード固有の追加割り当て (k210: LCD 用 MMIO) */
#endif

    /* satp に登録して変換を有効化する:
     *   上位 4 ビット = モード (8 = Sv39)
     *   下位 44 ビット = ページテーブルの物理ページ番号
     * sfence.vma は「変換のキャッシュ (TLB) を捨てて、新しい
     * 対応表で読み直して」という CPU への指示。 */
    uint64_t satp = (8ULL << 60) | ((uint64_t)root_table >> 12);
    w_satp(satp);
    BOARD_SFENCE_VMA();

    kputs("vm: Sv39 paging on (identity map)\n");
}

/* デモ用: マップされていない住所 (0x60000000: ユーザー領域の
 * 中段テーブルで何も割り当てていない場所) をわざと読む。
 * ページフォルト (load page fault) がトラップハンドラに届き、
 * scause と stval が表示されて止まる。
 * 「保護が働く瞬間」を目で見るためのもの。 */
void vm_fault_demo(void)
{
    volatile unsigned char *p = (volatile unsigned char *)0x60000000ULL;
    unsigned char c;

    uart_puts("\nvm: touching unmapped address 0x60000000 ...\n");
    c = *p;              /* ここでフォルトする */
    uart_putc((char)c);  /* 届くはずがない行 */
}

/* --- exec のためのアドレス変換と引数の配置 ------------------------- */

/* スタック末尾への引数と環境の配置 (vm.h の説明参照)。
 * 置き先は台帳のページで、書き込みは台帳経由の物理
 * アドレスで行う。配置は下から argv 配列、envp 配列、
 * 文字列群の順で、sp は従来どおり argv 配列の先頭
 * (16 バイト境界) である。古いバイナリは a2 を読まない
 * ので壊れない (doc/env-design.md 2.1) */
#define ARGV_MAX_TOKENS 32
#define ENV_MAX_TOKENS 64

/* 文字列 1 本を cursor の下へ置き、新しい cursor を返す。
 * 置いた場所の VA が *va に返る。置けなければ 0 */
static uint64_t stack_place_string(struct user_pages *up,
                                   uint64_t cursor, const char *s,
                                   uint64_t *va)
{
    uint64_t len = 0, j;

    while (s[len] != '\0') {
        len++;
    }
    len++;  /* NUL の分 */
    cursor -= len;
    for (j = 0; j < len; j++) {
        uint64_t pa = vm_pages_va_to_pa(up, cursor + j);
        if (pa == 0) {
            return 0;
        }
        *(char *)pa = s[j];
    }
    *va = cursor;
    return cursor;
}

uint64_t user_stack_setup_argv_env(struct user_pages *up, int argc,
                                   const char *const *tokens,
                                   int envc,
                                   const char *const *env_tokens,
                                   uint64_t *argv_va,
                                   uint64_t *envp_va)
{
    uint64_t str_va[ARGV_MAX_TOKENS];
    uint64_t env_va[ENV_MAX_TOKENS];
    uint64_t cursor = USER_STACK_TOP_VA;  /* 末尾 (排他的) */
    int i;

    if (argc < 0 || argc > ARGV_MAX_TOKENS ||
        envc < 0 || envc > ENV_MAX_TOKENS) {
        return 0;  /* 呼び出し側で検証済みのはずの上限 */
    }
    /* 文字列と両配列と整列の余りが収まる分だけ、末尾側の
     * スタックページを用意しておく */
    {
        uint64_t need = (uint64_t)(argc + 1 + envc + 1) * 8 + 16;
        int j;
        for (j = 0; j < argc; j++) {
            uint64_t len = 0;
            while (tokens[j][len] != '\0') {
                len++;
            }
            need += len + 1;
        }
        for (j = 0; j < envc; j++) {
            uint64_t len = 0;
            while (env_tokens[j][len] != '\0') {
                len++;
            }
            need += len + 1;
        }
        if (vm_stack_prepare(up, need) != 0) {
            return 0;
        }
    }
    /* 文字列を末尾から積む (環境、引数の順に下へ) */
    for (i = envc - 1; i >= 0; i--) {
        cursor = stack_place_string(up, cursor, env_tokens[i],
                                    &env_va[i]);
        if (cursor == 0) {
            return 0;
        }
    }
    for (i = argc - 1; i >= 0; i--) {
        cursor = stack_place_string(up, cursor, tokens[i],
                                    &str_va[i]);
        if (cursor == 0) {
            return 0;
        }
    }
    /* その下に argv 配列と envp 配列を並べる。argv 配列の
     * 先頭を 16 バイト境界に揃え、そこが新しい sp。
     * envp 配列は argv[argc] = NULL の直後に続く */
    cursor -= (uint64_t)(argc + 1 + envc + 1) * 8;
    cursor &= ~15ULL;
    for (i = 0; i <= argc; i++) {
        uint64_t pa = vm_pages_va_to_pa(up, cursor + (uint64_t)i * 8);
        if (pa == 0) {
            return 0;
        }
        *(uint64_t *)pa = i < argc ? str_va[i] : 0;
    }
    *argv_va = cursor;
    cursor += (uint64_t)(argc + 1) * 8;
    for (i = 0; i <= envc; i++) {
        uint64_t pa = vm_pages_va_to_pa(up, cursor + (uint64_t)i * 8);
        if (pa == 0) {
            return 0;
        }
        *(uint64_t *)pa = i < envc ? env_va[i] : 0;
    }
    *envp_va = cursor;
    return *argv_va;
}

/* 現在の段の台帳で訳す (trap.c のユーザーメモリコピー用) */
uint64_t user_va_to_pa(uint64_t va)
{
    return vm_pages_va_to_pa(&levels[cur_level], va);
}
