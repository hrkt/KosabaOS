/* kernel/boards/krane/xhci.c -- クリーンルーム Intel xHCI 1.2 + USB HID キーボード / CDC-ACM ドライバ
 *
 * 参照仕様 (doc/clean-room.md 準拠):
 *   - Intel eXtensible Host Controller Interface (xHCI) Specification Rev 1.2:
 *       §4.2 Host Controller Initialization
 *       §4.5–§4.6 Device Slot / Command Ring / Event Ring / Endpoint Configuration
 *       §5.3 Capability Registers (CAPLENGTH, HCSPARAMS1/2, HCCPARAMS1, DBOFF, RTSOFF)
 *       §5.4 Operational Registers (USBCMD, USBSTS, CRCR, DCBAAP, CONFIG, PORTSC)
 *       §5.5 Runtime Registers (Interrupter 0: IMAN, ERSTSZ, ERSTBA, ERDP)
 *       §6.1–§6.4 DCBAA, Slot/Endpoint/Input Context, TRB Formats (Multi-tier Route/TT)
 *   - Universal Serial Bus Specification Rev 2.0:
 *       §9.3–§9.6 Standard Device Requests / Descriptors
 *       §11.24 Hub Class Requests & Port Status (最大 2 段ハブ配下に対応)
 *   - USB Device Class Definition for HID v1.11:
 *       §7.2.1 GET_REPORT / §7.2.5 SET_PROTOCOL (Boot Protocol = 0)
 *       Appendix B.1 Boot Interface Keyboard 8-byte Report
 *   - USB HID Usage Tables v1.12 (§10 Keyboard/Keypad Page 0x07)
 *   - USB Class Definitions for Communication Devices (CDC) Rev 1.2 / PSTN 1.2:
 *       §4.2–§4.3 CDC Comm (0x02/0x02) & Data (0x0A) Bulk IN/OUT
 *       §6.3.10 SET_LINE_CODING (0x20) / §6.3.12 SET_CONTROL_LINE_STATE (0x22)
 *   - PCI Local Bus Specification Rev 3.0 / PCI Express Base Specification §7.2.2 (ECAM)
 *   - ARMv8-A Architecture Reference Manual (§C6.2.67 DC CVAC / DC CIVAC, DSB SY)
 *
 * 設計上の自前判断:
 *   - ポーリング専用 (IMAN.IE = 0): uart_try_getc() 経由で Event Ring の
 *     Cycle ビットを確認し、キー入力・CDC-ACM 受信を取りこぼさず取り出す。
 *   - 対象デバイス上限: 最大 2 台の HID Boot Keyboard + 1 台の USB CDC-ACM +
 *     最大 2 段の USB 2.0 ハブ (内蔵ハブ＋外付け USB-C ハブ経由の USB CDC-ACM デバイス対応)。
 *   - 全待機ループに Generic Timer (CNTPCT_EL0) ベースの有限タイムアウトを設け、
 *     xHCI / 周辺機器不在でも起動が止まらないようにする。
 */

#include <stdint.h>
#include "xhci.h"
#include "board.h"
#include "klog.h"
#include "mem.h"
#include "page.h"
#include "vm.h"

/* boot.c が DTB から採取した xHCI / PCIe ECAM 情報 */
extern uint64_t boot_xhci_base;
extern uint64_t boot_pci_ecam_base;
extern uint64_t boot_pci_mmio_base;
extern uint64_t boot_ramoops_console_pa;

/* ---- ARMv8-A タイマ & DMA キャッシュ保守 (§C6.2.67) ---- */

static uint64_t timer_now(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static uint64_t timer_freq(void)
{
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f != 0ULL ? f : BOARD_TIMER_HZ;
}

static void delay_ms(uint32_t ms)
{
    uint64_t ticks = (timer_freq() * (uint64_t)ms) / 1000ULL;
    uint64_t start = timer_now();
    if (ticks == 0ULL) {
        ticks = 1ULL;
    }
    while (timer_now() - start < ticks) {
    }
}

static uint64_t dcache_line_size(void)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return 4ULL << ((ctr >> 16) & 0xFULL);
}

/* CPU が書いた DMA バッファをメモリへ書き戻す (ARMv8-A DC CVAC) */
static void dma_clean(const void *ptr, uint64_t len)
{
    uint64_t line = dcache_line_size();
    uint64_t a = (uint64_t)(uintptr_t)ptr & ~(line - 1ULL);
    uint64_t end = (uint64_t)(uintptr_t)ptr + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; a < end; a += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* デバイスが書いた DMA バッファを CPU 読取前に無効化する (ARMv8-A DC CIVAC) */
static void dma_inv(void *ptr, uint64_t len)
{
    uint64_t line = dcache_line_size();
    uint64_t a = (uint64_t)(uintptr_t)ptr & ~(line - 1ULL);
    uint64_t end = (uint64_t)(uintptr_t)ptr + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ---- MMIO アクセサ ---- */

static inline uint32_t mmio_r32(uint64_t addr)
{
    uint32_t v = *(volatile uint32_t *)(uintptr_t)addr;
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void mmio_w32(uint64_t addr, uint32_t v)
{
    __asm__ volatile("dsb st" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)addr = v;
    __asm__ volatile("dsb st" ::: "memory");
}

static inline void mmio_w64(uint64_t addr, uint64_t v)
{
    /* xHCI §5.2: 64bit レジスタは下位 32bit → 上位 32bit の順に書くのが安全 */
    mmio_w32(addr, (uint32_t)(v & 0xFFFFFFFFULL));
    mmio_w32(addr + 4ULL, (uint32_t)(v >> 32));
}

/* ---- xHCI 構造体・定数 (Intel xHCI Rev 1.2 §5, §6) ---- */

struct xhci_trb {
    uint64_t param;
    uint32_t status;
    uint32_t ctrl;
};

struct xhci_erst_entry {
    uint64_t ring_base;
    uint32_t ring_size;
    uint32_t rsvd;
};

/* Capability registers (§5.3) */
#define XHCI_CAP_CAPLENGTH   0x00ULL
#define XHCI_CAP_HCSPARAMS1  0x04ULL
#define XHCI_CAP_HCSPARAMS2  0x08ULL
#define XHCI_CAP_HCCPARAMS1  0x10ULL
#define XHCI_CAP_DBOFF       0x14ULL
#define XHCI_CAP_RTSOFF      0x18ULL

/* Operational registers (§5.4) */
#define XHCI_OP_USBCMD       0x00ULL
#define XHCI_OP_USBSTS       0x04ULL
#define XHCI_OP_CRCR         0x18ULL
#define XHCI_OP_DCBAAP       0x30ULL
#define XHCI_OP_CONFIG       0x38ULL
#define XHCI_OP_PORTSC_BASE  0x400ULL

#define USBCMD_RS            (1U << 0)
#define USBCMD_HCRST         (1U << 1)
#define USBSTS_HCH           (1U << 0)
#define USBSTS_CNR           (1U << 11)

/* PORTSC (§5.4.8) */
#define PORTSC_CCS           (1U << 0)
#define PORTSC_PED           (1U << 1)
#define PORTSC_PR            (1U << 4)
#define PORTSC_PP            (1U << 9)
#define PORTSC_SPEED_SHIFT   10
#define PORTSC_SPEED_MASK    (0xFU << 10)
#define PORTSC_CSC           (1U << 17)
#define PORTSC_PEC           (1U << 18)
#define PORTSC_WRC           (1U << 19)
#define PORTSC_OCC           (1U << 20)
#define PORTSC_PRC           (1U << 21)
#define PORTSC_PLC           (1U << 22)
#define PORTSC_CEC           (1U << 23)
#define PORTSC_RW1C_MASK     (PORTSC_CSC | PORTSC_PEC | PORTSC_WRC | \
                              PORTSC_OCC | PORTSC_PRC | PORTSC_PLC | PORTSC_CEC)

/* Runtime Interrupter 0 (§5.5.2) */
#define XHCI_IR0_OFF         0x20ULL
#define XHCI_IR_IMAN         0x00ULL
#define XHCI_IR_ERSTSZ       0x08ULL
#define XHCI_IR_ERSTBA       0x10ULL
#define XHCI_IR_ERDP         0x18ULL
#define ERDP_EHB             (1ULL << 3)

/* TRB Types (§6.4.6 Table 6-91) */
#define TRB_TYPE_NORMAL      1U
#define TRB_TYPE_SETUP       2U
#define TRB_TYPE_DATA        3U
#define TRB_TYPE_STATUS      4U
#define TRB_TYPE_LINK        6U
#define TRB_TYPE_ENABLE_SLOT 9U
#define TRB_TYPE_ADDR_DEV    11U
#define TRB_TYPE_CONFIG_EP   12U
#define TRB_TYPE_EVAL_CTX    13U
#define TRB_TYPE_XFER_EVT    32U
#define TRB_TYPE_CMD_EVT     33U
#define TRB_TYPE_PORT_EVT    34U

#define TRB_CC_SUCCESS       1U
#define TRB_CC_SHORT_PKT     13U

#define TRB_CTRL_CYCLE       (1U << 0)
#define TRB_CTRL_TC          (1U << 1)
#define TRB_CTRL_ISP         (1U << 2)
#define TRB_CTRL_IOC         (1U << 5)
#define TRB_CTRL_IDT         (1U << 6)
#define TRB_CTRL_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_CTRL_DIR_IN      (1U << 16)
#define TRB_CTRL_TRT_NO_DATA (0U << 16)
#define TRB_CTRL_TRT_OUT     (2U << 16)
#define TRB_CTRL_TRT_IN      (3U << 16)
#define TRB_CTRL_SLOT(s)     ((uint32_t)(s) << 24)

/* 固定上限 (自前判断) */
#define XHCI_MAX_SLOTS       16
#define XHCI_CMD_RING_LEN    64
#define XHCI_EVT_RING_LEN    64
#define XHCI_EP0_RING_LEN    32
#define XHCI_INT_RING_LEN    32
#define XHCI_MAX_KBDS        2
#define XHCI_MAX_HUBS        4
#define XHCI_MAX_SCRATCH     32
#define KBD_CHAR_RING_SIZE   64
#define CDC_RX_RING_SIZE     256
#define XHCI_BULK_RING_LEN   32

/* ---- 静的 DMA バッファ (ページ境界跨ぎ防止のため 4KB 整列、xHCI §6.1–§6.4) ---- */

static uint64_t xhci_dcbaa[XHCI_MAX_SLOTS + 1] __attribute__((aligned(4096)));
static uint64_t xhci_scratch_arr[XHCI_MAX_SCRATCH] __attribute__((aligned(4096)));
static struct xhci_trb xhci_cmd_ring[XHCI_CMD_RING_LEN] __attribute__((aligned(4096)));
static struct xhci_trb xhci_evt_ring[XHCI_EVT_RING_LEN] __attribute__((aligned(4096)));
static struct xhci_erst_entry xhci_erst[1] __attribute__((aligned(64)));

/* 64B コンテキスト時でも最大 33 エントリ = 2112B → 4KB 境界で確保 */
static uint8_t xhci_input_ctx[4096] __attribute__((aligned(4096)));
static uint8_t xhci_dev_ctx[XHCI_MAX_SLOTS + 1][2048] __attribute__((aligned(4096)));
static struct xhci_trb xhci_ep0_ring[XHCI_MAX_SLOTS + 1][XHCI_EP0_RING_LEN]
    __attribute__((aligned(4096)));
static uint8_t xhci_ctl_buf[512] __attribute__((aligned(4096)));

struct xhci_kbd_dev {
    int active;
    uint32_t slot_id;
    uint32_t dci;
    uint32_t mps;
    uint16_t iface;
    uint32_t ring_idx;
    uint32_t ring_cycle;
    uint8_t prev_keys[6];
    uint8_t last_gr_raw[16];
    int caps_lock;
    struct xhci_trb ring[XHCI_INT_RING_LEN] __attribute__((aligned(64)));
    uint8_t report[64] __attribute__((aligned(64)));
};

static struct xhci_kbd_dev xhci_kbds[XHCI_MAX_KBDS] __attribute__((aligned(4096)));
static struct xhci_trb xhci_hub_rings[XHCI_MAX_HUBS][16] __attribute__((aligned(4096)));
static uint32_t xhci_hub_count;
static struct {
    uint32_t slot_id;
    uint32_t tier;
    uint32_t nports;
} xhci_hubs[XHCI_MAX_HUBS];
static uint32_t xhci_hub_info_count;

/* USB-IF CDC-ACM (仮想シリアル: Bulk IN / Bulk OUT) デバイス状態 */
struct xhci_cdc_dev {
    int active;
    uint32_t slot_id;
    uint32_t dci_in;
    uint32_t dci_out;
    uint32_t mps_in;
    uint32_t mps_out;
    uint32_t in_req_len;
    uint32_t tx_idx;
    uint32_t tx_cycle;
    uint32_t rx_idx;
    uint32_t rx_cycle;
    struct xhci_trb tx_ring[XHCI_BULK_RING_LEN] __attribute__((aligned(64)));
    struct xhci_trb rx_ring[XHCI_BULK_RING_LEN] __attribute__((aligned(64)));
    uint8_t tx_buf[64] __attribute__((aligned(64)));
    uint8_t rx_buf[64] __attribute__((aligned(64)));
};

static struct xhci_cdc_dev xhci_cdc __attribute__((aligned(4096)));
static uint8_t cdc_rx_chars[CDC_RX_RING_SIZE];
static uint32_t cdc_rx_head;
static uint32_t cdc_rx_tail;
static uint32_t cdc_tx_len;
static int cdc_tx_busy;

static void cdc_rx_push(uint8_t b)
{
    uint32_t next = (cdc_rx_head + 1U) % CDC_RX_RING_SIZE;
    if (next == cdc_rx_tail) {
        return;
    }
    cdc_rx_chars[cdc_rx_head] = b;
    cdc_rx_head = next;
}

/* コントローラ状態 */
static int xhci_ready;
static uint64_t xhci_cap_base;
static uint64_t xhci_op_base;
static uint64_t xhci_rt_base;
static uint64_t xhci_db_base;
static uint32_t xhci_ctx_size;     /* 32 or 64 (HCCPARAMS1.CSZ) */
static uint32_t xhci_max_slots;
static uint32_t xhci_max_ports;

static uint32_t cmd_enq;
static uint32_t cmd_cycle;
static uint32_t evt_deq;
static uint32_t evt_cycle;

static uint32_t ep0_enq[XHCI_MAX_SLOTS + 1];
static uint32_t ep0_cycle[XHCI_MAX_SLOTS + 1];

/* 変換済み ASCII / ESC バイト列の入力リング */
static uint8_t kbd_chars[KBD_CHAR_RING_SIZE];
static uint32_t kbd_char_head;
static uint32_t kbd_char_tail;

static void kbd_push_byte(uint8_t b)
{
    uint32_t next = (kbd_char_head + 1U) % KBD_CHAR_RING_SIZE;
    if (next == kbd_char_tail) {
        return;
    }
    kbd_chars[kbd_char_head] = b;
    kbd_char_head = next;
}

static void kbd_push_str(const char *s)
{
    while (*s != '\0') {
        kbd_push_byte((uint8_t)*s++);
    }
}

/* ---- USB HID Usage Tables v1.12 (§10 Keyboard/Keypad Page 0x07) ---- */

static const char hid_map_normal[128] = {
    [0x04] = 'a', [0x05] = 'b', [0x06] = 'c', [0x07] = 'd',
    [0x08] = 'e', [0x09] = 'f', [0x0A] = 'g', [0x0B] = 'h',
    [0x0C] = 'i', [0x0D] = 'j', [0x0E] = 'k', [0x0F] = 'l',
    [0x10] = 'm', [0x11] = 'n', [0x12] = 'o', [0x13] = 'p',
    [0x14] = 'q', [0x15] = 'r', [0x16] = 's', [0x17] = 't',
    [0x18] = 'u', [0x19] = 'v', [0x1A] = 'w', [0x1B] = 'x',
    [0x1C] = 'y', [0x1D] = 'z',
    [0x1E] = '1', [0x1F] = '2', [0x20] = '3', [0x21] = '4',
    [0x22] = '5', [0x23] = '6', [0x24] = '7', [0x25] = '8',
    [0x26] = '9', [0x27] = '0',
    [0x28] = '\n', [0x29] = 0x1B, [0x2A] = 0x7F, [0x2B] = '\t',
    [0x2C] = ' ',  [0x2D] = '-',  [0x2E] = '=',  [0x2F] = '[',
    [0x30] = ']',  [0x31] = '\\', [0x32] = '#',  [0x33] = ';',
    [0x34] = '\'', [0x35] = '`',  [0x36] = ',',  [0x37] = '.',
    [0x38] = '/',
    /* Keypad (§10) */
    [0x54] = '/', [0x55] = '*', [0x56] = '-', [0x57] = '+',
    [0x58] = '\n', [0x59] = '1', [0x5A] = '2', [0x5B] = '3',
    [0x5C] = '4', [0x5D] = '5', [0x5E] = '6', [0x5F] = '7',
    [0x60] = '8', [0x61] = '9', [0x62] = '0', [0x63] = '.',
};

static const char hid_map_shift[128] = {
    [0x04] = 'A', [0x05] = 'B', [0x06] = 'C', [0x07] = 'D',
    [0x08] = 'E', [0x09] = 'F', [0x0A] = 'G', [0x0B] = 'H',
    [0x0C] = 'I', [0x0D] = 'J', [0x0E] = 'K', [0x0F] = 'L',
    [0x10] = 'M', [0x11] = 'N', [0x12] = 'O', [0x13] = 'P',
    [0x14] = 'Q', [0x15] = 'R', [0x16] = 'S', [0x17] = 'T',
    [0x18] = 'U', [0x19] = 'V', [0x1A] = 'W', [0x1B] = 'X',
    [0x1C] = 'Y', [0x1D] = 'Z',
    [0x1E] = '!', [0x1F] = '@', [0x20] = '#', [0x21] = '$',
    [0x22] = '%', [0x23] = '^', [0x24] = '&', [0x25] = '*',
    [0x26] = '(', [0x27] = ')',
    [0x28] = '\n', [0x29] = 0x1B, [0x2A] = 0x7F, [0x2B] = '\t',
    [0x2C] = ' ',  [0x2D] = '_',  [0x2E] = '+',  [0x2F] = '{',
    [0x30] = '}',  [0x31] = '|',  [0x32] = '~',  [0x33] = ':',
    [0x34] = '"',  [0x35] = '~',  [0x36] = '<',  [0x37] = '>',
    [0x38] = '?',
};

static void hid_emit_key(struct xhci_kbd_dev *k, uint8_t mod, uint8_t code)
{
    int shift = ((mod & 0x22U) != 0U); /* Left/Right Shift */
    int ctrl = ((mod & 0x11U) != 0U);  /* Left/Right Ctrl */
    char ch;

    if (code == 0x39U) { /* Caps Lock */
        k->caps_lock = !k->caps_lock;
        return;
    }
    /* 特殊キー → VT100 エスケープシーケンス */
    if (code == 0x52U) { kbd_push_str("\033[A"); return; } /* Up */
    if (code == 0x51U) { kbd_push_str("\033[B"); return; } /* Down */
    if (code == 0x4FU) { kbd_push_str("\033[C"); return; } /* Right */
    if (code == 0x50U) { kbd_push_str("\033[D"); return; } /* Left */
    if (code == 0x4AU) { kbd_push_str("\033[H"); return; } /* Home */
    if (code == 0x4DU) { kbd_push_str("\033[F"); return; } /* End */
    if (code == 0x4CU) { kbd_push_str("\033[3~"); return; } /* Delete */

    if (code >= 128U) {
        return;
    }
    if (ctrl && code >= 0x04U && code <= 0x1DU) {
        /* Ctrl+A .. Ctrl+Z -> 0x01 .. 0x1A (Ctrl+C = 0x03, Ctrl+D = 0x04) */
        kbd_push_byte((uint8_t)(code - 0x04U + 1U));
        return;
    }
    if (code >= 0x04U && code <= 0x1DU) {
        int upper = shift ^ k->caps_lock;
        ch = upper ? hid_map_shift[code] : hid_map_normal[code];
    } else {
        ch = shift ? hid_map_shift[code] : hid_map_normal[code];
    }
    if (ch != 0) {
        kbd_push_byte((uint8_t)ch);
    }
}

/* HID Boot Keyboard 8-byte レポートのデコード (HID 1.11 Appendix B.1) */
static void hid_process_report(struct xhci_kbd_dev *k)
{
    uint8_t mod = k->report[0];
    int i, j;

    /* ロールオーバーエラー (0x01) を含むレポートは無視 */
    for (i = 0; i < 6; i++) {
        if (k->report[2 + i] == 0x01U) {
            return;
        }
    }
    for (i = 0; i < 6; i++) {
        uint8_t kc = k->report[2 + i];
        int was_down = 0;
        if (kc == 0U) {
            continue;
        }
        for (j = 0; j < 6; j++) {
            if (k->prev_keys[j] == kc) {
                was_down = 1;
                break;
            }
        }
        if (!was_down) {
            hid_emit_key(k, mod, kc);
        }
    }
    for (i = 0; i < 6; i++) {
        k->prev_keys[i] = k->report[2 + i];
    }
}

/* ---- xHCI リング操作 (Command / Event / Transfer) ---- */

static inline void xhci_ring_doorbell(uint32_t slot, uint32_t target)
{
    mmio_w32(xhci_db_base + (uint64_t)slot * 4ULL, target);
}

static void xhci_evt_advance(void)
{
    uint64_t erdp;
    evt_deq++;
    if (evt_deq >= XHCI_EVT_RING_LEN) {
        evt_deq = 0U;
        evt_cycle ^= 1U;
    }
    erdp = (uint64_t)(uintptr_t)&xhci_evt_ring[evt_deq];
    mmio_w64(xhci_rt_base + XHCI_IR0_OFF + XHCI_IR_ERDP, erdp | ERDP_EHB);
}

/* Event Ring から 1 件取り出す (無ければ 0)。キャッシュ無効化を含む */
static int xhci_evt_pop(struct xhci_trb *out)
{
    struct xhci_trb *e = &xhci_evt_ring[evt_deq];
    dma_inv(e, sizeof(*e));
    if ((e->ctrl & TRB_CTRL_CYCLE) != evt_cycle) {
        return 0;
    }
    *out = *e;
    xhci_evt_advance();
    return 1;
}

/* Command Ring へ 1 TRB 投入して完了イベントを待つ (xHCI §4.6.1) */
static int xhci_cmd(uint64_t param, uint32_t status, uint32_t ctrl,
                    uint32_t *slot_out)
{
    uint32_t idx = cmd_enq;
    struct xhci_trb *t = &xhci_cmd_ring[idx];
    uint64_t cmd_pa = (uint64_t)(uintptr_t)t;
    uint64_t deadline;

    t->param = param;
    t->status = status;
    t->ctrl = (ctrl & ~TRB_CTRL_CYCLE) | cmd_cycle;
    dma_clean(t, sizeof(*t));

    cmd_enq++;
    if (cmd_enq >= XHCI_CMD_RING_LEN - 1U) {
        struct xhci_trb *link = &xhci_cmd_ring[XHCI_CMD_RING_LEN - 1U];
        link->param = (uint64_t)(uintptr_t)xhci_cmd_ring;
        link->status = 0U;
        link->ctrl = TRB_CTRL_TYPE(TRB_TYPE_LINK) | TRB_CTRL_TC | cmd_cycle;
        dma_clean(link, sizeof(*link));
        cmd_enq = 0U;
        cmd_cycle ^= 1U;
    }

    xhci_ring_doorbell(0U, 0U);

    deadline = timer_now() + (timer_freq() / 5ULL); /* 200 ms */
    while (timer_now() < deadline) {
        struct xhci_trb ev;
        if (!xhci_evt_pop(&ev)) {
            continue;
        }
        uint32_t etype = (ev.ctrl >> 10) & 0x3FU;
        if (etype == TRB_TYPE_CMD_EVT && ev.param == cmd_pa) {
            uint32_t cc = (ev.status >> 24) & 0xFFU;
            if (slot_out != 0) {
                *slot_out = (ev.ctrl >> 24) & 0xFFU;
            }
            return (cc == TRB_CC_SUCCESS) ? 0 : -(int)cc;
        }
    }
    return -1;
}

static void ep0_push(uint32_t slot, uint64_t param, uint32_t status,
                     uint32_t ctrl)
{
    struct xhci_trb *ring = xhci_ep0_ring[slot];
    uint32_t idx = ep0_enq[slot];
    uint32_t cyc = ep0_cycle[slot];
    struct xhci_trb *t = &ring[idx];

    t->param = param;
    t->status = status;
    t->ctrl = (ctrl & ~TRB_CTRL_CYCLE) | cyc;
    dma_clean(t, sizeof(*t));

    idx++;
    if (idx >= XHCI_EP0_RING_LEN - 1U) {
        struct xhci_trb *link = &ring[XHCI_EP0_RING_LEN - 1U];
        link->param = (uint64_t)(uintptr_t)ring;
        link->status = 0U;
        link->ctrl = TRB_CTRL_TYPE(TRB_TYPE_LINK) | TRB_CTRL_TC | cyc;
        dma_clean(link, sizeof(*link));
        idx = 0U;
        cyc ^= 1U;
    }
    ep0_enq[slot] = idx;
    ep0_cycle[slot] = cyc;
}

static void xhci_dispatch_event(const struct xhci_trb *ev);

/* EP0 制御転送 (USB 2.0 §9.3 / xHCI §4.11.2.2) */
static int xhci_ctrl_xfer(uint32_t slot, uint8_t bmReqType, uint8_t bReq,
                          uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                          void *data)
{
    uint64_t setup = (uint64_t)bmReqType |
                     ((uint64_t)bReq << 8) |
                     ((uint64_t)wValue << 16) |
                     ((uint64_t)wIndex << 32) |
                     ((uint64_t)wLength << 48);
    int dir_in = ((bmReqType & 0x80U) != 0U);
    uint32_t trt = (wLength == 0U) ? TRB_CTRL_TRT_NO_DATA
                                   : (dir_in ? TRB_CTRL_TRT_IN : TRB_CTRL_TRT_OUT);
    uint64_t deadline;

    if (wLength > 0U && data != 0) {
        if (dir_in) {
            memset(data, 0, wLength);
            dma_clean(data, wLength);
        } else {
            dma_clean(data, wLength);
        }
    }

    ep0_push(slot, setup, 8U,
             TRB_CTRL_TYPE(TRB_TYPE_SETUP) | TRB_CTRL_IDT | trt);
    if (wLength > 0U && data != 0) {
        ep0_push(slot, (uint64_t)(uintptr_t)data, (uint32_t)wLength,
                 TRB_CTRL_TYPE(TRB_TYPE_DATA) | (dir_in ? TRB_CTRL_DIR_IN : 0U));
    }
    /* Status Stage の DIR は Data Stage の逆 (データ無しのときは IN) */
    ep0_push(slot, 0ULL, 0U,
             TRB_CTRL_TYPE(TRB_TYPE_STATUS) | TRB_CTRL_IOC |
             ((wLength > 0U && dir_in) ? 0U : TRB_CTRL_DIR_IN));

    xhci_ring_doorbell(slot, 1U); /* EP0 DCI = 1 */

    deadline = timer_now() + (timer_freq() / 5ULL); /* 200 ms */
    while (timer_now() < deadline) {
        struct xhci_trb ev;
        if (!xhci_evt_pop(&ev)) {
            continue;
        }
        uint32_t etype = (ev.ctrl >> 10) & 0x3FU;
        uint32_t eslot = (ev.ctrl >> 24) & 0xFFU;
        uint32_t eep = (ev.ctrl >> 16) & 0x1FU;
        if (etype == TRB_TYPE_XFER_EVT && eslot == slot && eep == 1U) {
            uint32_t cc = (ev.status >> 24) & 0xFFU;
            if (wLength > 0U && dir_in && data != 0) {
                dma_inv(data, wLength);
            }
            return (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT) ? 0 : -(int)cc;
        }
        xhci_dispatch_event(&ev);
    }
    return -1;
}

/* コンテキストポインタ (HCCPARAMS1.CSZ で 32B / 64B 両対応) */
static inline uint32_t *ictx_at(uint32_t idx)
{
    return (uint32_t *)(void *)(xhci_input_ctx + (uint64_t)idx * (uint64_t)xhci_ctx_size);
}

static inline uint32_t *dctx_at(uint32_t slot, uint32_t idx)
{
    return (uint32_t *)(void *)(xhci_dev_ctx[slot] + (uint64_t)idx * (uint64_t)xhci_ctx_size);
}

/* Interrupt IN EP へ次のレポート受信 TRB を投入する */
static void kbd_queue_trb(struct xhci_kbd_dev *k)
{
    uint32_t idx = k->ring_idx;
    struct xhci_trb *t = &k->ring[idx];
    uint32_t len = k->mps;
    if (len < 8U) {
        len = 8U;
    }
    if (len > 64U) {
        len = 64U;
    }

    dma_inv(k->report, 64U);
    t->param = (uint64_t)(uintptr_t)k->report;
    t->status = len;
    t->ctrl = TRB_CTRL_TYPE(TRB_TYPE_NORMAL) | TRB_CTRL_ISP | TRB_CTRL_IOC | k->ring_cycle;
    dma_clean(t, sizeof(*t));

    idx++;
    if (idx >= XHCI_INT_RING_LEN - 1U) {
        struct xhci_trb *link = &k->ring[XHCI_INT_RING_LEN - 1U];
        link->param = (uint64_t)(uintptr_t)k->ring;
        link->status = 0U;
        link->ctrl = TRB_CTRL_TYPE(TRB_TYPE_LINK) | TRB_CTRL_TC | k->ring_cycle;
        dma_clean(link, sizeof(*link));
        idx = 0U;
        k->ring_cycle ^= 1U;
    }
    k->ring_idx = idx;
    xhci_ring_doorbell(k->slot_id, k->dci);
}

/* xHCI §6.2.3.6 Table 6-12: USB bInterval → xHCI Interval (125us 指数) */
static uint32_t xhci_calc_interval(uint32_t speed, uint8_t bInterval)
{
    if (speed == 1U || speed == 2U) {
        /* FS / LS: bInterval は ms (1..255)。2^(n-3) <= bInterval となる最大 n (3..10) */
        uint32_t n = 3U;
        uint32_t ms = bInterval > 0U ? (uint32_t)bInterval : 10U;
        while (n < 10U && (1U << (n - 2U)) <= ms) {
            n++;
        }
        return n;
    }
    /* HS / SS: 1..16 -> 0..15 */
    if (bInterval == 0U) {
        return 3U;
    }
    return (bInterval <= 16U) ? (uint32_t)(bInterval - 1U) : 15U;
}

static uint32_t ep0_default_mps(uint32_t speed)
{
    if (speed == 2U) {
        return 8U;   /* Low Speed */
    }
    if (speed >= 4U) {
        return 512U; /* SuperSpeed */
    }
    return 64U;      /* Full / High Speed */
}

static void cdc_queue_in_trb(void)
{
    struct xhci_cdc_dev *c = &xhci_cdc;
    uint32_t idx = c->rx_idx;
    struct xhci_trb *t = &c->rx_ring[idx];
    uint32_t len = c->mps_in;

    if (!c->active) {
        return;
    }
    if (len == 0U || len > 64U) {
        len = 64U;
    }
    c->in_req_len = len;
    dma_inv(c->rx_buf, 64U);
    t->param = (uint64_t)(uintptr_t)c->rx_buf;
    t->status = len;
    t->ctrl = TRB_CTRL_TYPE(TRB_TYPE_NORMAL) | TRB_CTRL_ISP | TRB_CTRL_IOC | c->rx_cycle;
    dma_clean(t, sizeof(*t));

    idx++;
    if (idx >= XHCI_BULK_RING_LEN - 1U) {
        struct xhci_trb *link = &c->rx_ring[XHCI_BULK_RING_LEN - 1U];
        link->param = (uint64_t)(uintptr_t)c->rx_ring;
        link->status = 0U;
        link->ctrl = TRB_CTRL_TYPE(TRB_TYPE_LINK) | TRB_CTRL_TC | c->rx_cycle;
        dma_clean(link, sizeof(*link));
        idx = 0U;
        c->rx_cycle ^= 1U;
    }
    c->rx_idx = idx;
    xhci_ring_doorbell(c->slot_id, c->dci_in);
}

static void enumerate_hub(uint32_t hub_slot, uint32_t hub_root_port,
                          uint32_t hub_speed, uint32_t hub_route,
                          uint32_t hub_tier, uint32_t hub_tt_slot,
                          uint32_t hub_tt_port, int hub_depth,
                          uint8_t cfg_val, uint8_t hub_ep,
                          uint16_t hub_mps, uint8_t hub_ival);

/* 1 台の USB デバイスを Enable Slot → Address → Descriptor 解析し、
 * HID Boot Keyboard / USB CDC-ACM Serial / 多段 USB Hub として初期化する */
static void enumerate_device(uint32_t root_port, uint32_t speed,
                             uint32_t route, uint32_t tier,
                             uint32_t parent_hub_slot,
                             uint32_t parent_port, int hub_depth)
{
    uint32_t slot = 0U;
    uint32_t *icc, *sc, *ep0;
    uint32_t mps0;
    uint8_t dev_class;
    uint16_t cfg_total;
    uint8_t cfg_val = 0U;
    int kbd_if = -1;
    uint8_t kbd_ep = 0U;
    uint16_t kbd_mps = 8U;
    uint8_t kbd_ival = 10U;
    int cdc_comm_if = -1;
    uint8_t cdc_in_ep = 0U;
    uint16_t cdc_in_mps = 64U;
    uint8_t cdc_out_ep = 0U;
    uint16_t cdc_out_mps = 64U;
    int is_hub = 0;
    uint8_t hub_ep = 0U;
    uint16_t hub_mps = 1U;
    uint8_t hub_ival = 12U;
    uint32_t pos;

    if (xhci_cmd(0ULL, 0U, TRB_CTRL_TYPE(TRB_TYPE_ENABLE_SLOT), &slot) != 0) {
        kputs("xhci: enable_slot failed\n");
        return;
    }
    if (slot == 0U || slot > XHCI_MAX_SLOTS) {
        return;
    }

    memset(xhci_dev_ctx[slot], 0, sizeof(xhci_dev_ctx[slot]));
    memset(xhci_ep0_ring[slot], 0, sizeof(xhci_ep0_ring[slot]));
    ep0_enq[slot] = 0U;
    ep0_cycle[slot] = 1U;
    dma_clean(xhci_dev_ctx[slot], sizeof(xhci_dev_ctx[slot]));
    dma_clean(xhci_ep0_ring[slot], sizeof(xhci_ep0_ring[slot]));

    xhci_dcbaa[slot] = (uint64_t)(uintptr_t)xhci_dev_ctx[slot];
    dma_clean(&xhci_dcbaa[slot], sizeof(xhci_dcbaa[slot]));

    /* Address Device Command (xHCI §4.6.5, §6.2.2, §6.2.3) */
    memset(xhci_input_ctx, 0, sizeof(xhci_input_ctx));
    icc = ictx_at(0U);
    sc = ictx_at(1U);
    ep0 = ictx_at(2U);

    icc[1] = (1U << 0) | (1U << 1); /* Add Slot + EP0 */
    sc[0] = (route & 0xFFFFFU) | ((speed & 0xFU) << 20) | (1U << 27);
    sc[1] = (root_port & 0xFFU) << 16;
    if (parent_hub_slot != 0U) {
        sc[2] = (parent_hub_slot & 0xFFU) | ((parent_port & 0xFFU) << 8);
    }

    mps0 = ep0_default_mps(speed);
    ep0[1] = (3U << 1) | (4U << 3) | (mps0 << 16); /* CErr=3, Control Bidir */
    {
        uint64_t trdp = (uint64_t)(uintptr_t)xhci_ep0_ring[slot] | 1ULL;
        ep0[2] = (uint32_t)(trdp & 0xFFFFFFFFULL);
        ep0[3] = (uint32_t)(trdp >> 32);
    }
    ep0[4] = 8U; /* Average TRB Length = 8 */
    dma_clean(xhci_input_ctx, (uint64_t)xhci_ctx_size * 4ULL);

    {
        int rc = xhci_cmd((uint64_t)(uintptr_t)xhci_input_ctx, 0U,
                          TRB_CTRL_TYPE(TRB_TYPE_ADDR_DEV) | TRB_CTRL_SLOT(slot), 0);
        if (rc == -4) {
            /* USB 2.0 §7.1.7.3: Transaction Error 時は 50ms 待って 1 回再試行 */
            delay_ms(50U);
            rc = xhci_cmd((uint64_t)(uintptr_t)xhci_input_ctx, 0U,
                          TRB_CTRL_TYPE(TRB_TYPE_ADDR_DEV) | TRB_CTRL_SLOT(slot), 0);
        }
        if (rc != 0) {
            kputs("xhci: addr_dev failed slot=");
            kput_dec(slot);
            kputs(" rc=");
            kput_dec((uint64_t)(rc < 0 ? -rc : rc));
            kputs(" psc=");
            kput_hex(mmio_r32(xhci_op_base + XHCI_OP_PORTSC_BASE +
                              (uint64_t)(root_port - 1U) * 0x10ULL));
            kputc('\n');
            return;
        }
    }

    /* USB 2.0 §9.2.6.3: SetAddress() 後のアドレス切替回復待ち (最低 2 ms、MCU 搭載機器向けに 15 ms) */
    delay_ms(15U);

    /* GET_DESCRIPTOR (Device, 先頭 8 バイトで bMaxPacketSize0 を確認) */
    {
        int rc = xhci_ctrl_xfer(slot, 0x80U, 0x06U, 0x0100U, 0U, 8U, xhci_ctl_buf);
        if (rc != 0) {
            delay_ms(30U);
            rc = xhci_ctrl_xfer(slot, 0x80U, 0x06U, 0x0100U, 0U, 8U, xhci_ctl_buf);
        }
        if (rc != 0) {
            kputs("xhci: get_dev_desc8 failed slot=");
            kput_dec(slot);
            kputs(" rc=");
            kput_dec((uint64_t)(rc < 0 ? -rc : rc));
            kputs(" spd=");
            kput_dec(speed);
            kputs(" tt=");
            kput_dec(parent_hub_slot);
            kputc('.');
            kput_dec(parent_port);
            kputc('\n');
            return;
        }
    }
    if (speed == 1U && xhci_ctl_buf[7] != 0U && (uint32_t)xhci_ctl_buf[7] != mps0) {
        /* Full-Speed で EP0 MPS != 64 (例: 8/16/32) なら Evaluate Context で反映 */
        mps0 = (uint32_t)xhci_ctl_buf[7];
        memset(xhci_input_ctx, 0, sizeof(xhci_input_ctx));
        icc = ictx_at(0U);
        ep0 = ictx_at(2U);
        icc[1] = (1U << 1);
        ep0[1] = (3U << 1) | (4U << 3) | (mps0 << 16);
        dma_clean(xhci_input_ctx, (uint64_t)xhci_ctx_size * 4ULL);
        (void)xhci_cmd((uint64_t)(uintptr_t)xhci_input_ctx, 0U,
                       TRB_CTRL_TYPE(TRB_TYPE_EVAL_CTX) | TRB_CTRL_SLOT(slot), 0);
    }

    /* GET_DESCRIPTOR (Device 全 18 バイト) */
    if (xhci_ctrl_xfer(slot, 0x80U, 0x06U, 0x0100U, 0U, 18U, xhci_ctl_buf) != 0) {
        return;
    }
    dev_class = xhci_ctl_buf[4];
    kputs("xhci: dev slot=");
    kput_dec(slot);
    kputs(" vid:pid=");
    kput_hex((uint64_t)((uint16_t)xhci_ctl_buf[8] | ((uint16_t)xhci_ctl_buf[9] << 8)));
    kputc(':');
    kput_hex((uint64_t)((uint16_t)xhci_ctl_buf[10] | ((uint16_t)xhci_ctl_buf[11] << 8)));
    kputs(" cls=");
    kput_dec(dev_class);
    kputc('\n');
    if (dev_class == 0x09U) {
        is_hub = 1;
    }

    /* GET_DESCRIPTOR (Configuration ヘッダ 9 バイト → 全体取得) */
    if (xhci_ctrl_xfer(slot, 0x80U, 0x06U, 0x0200U, 0U, 9U, xhci_ctl_buf) != 0) {
        return;
    }
    cfg_total = (uint16_t)xhci_ctl_buf[2] | ((uint16_t)xhci_ctl_buf[3] << 8);
    cfg_val = xhci_ctl_buf[5];
    if (cfg_total > sizeof(xhci_ctl_buf)) {
        cfg_total = (uint16_t)sizeof(xhci_ctl_buf);
    }
    if (xhci_ctrl_xfer(slot, 0x80U, 0x06U, 0x0200U, 0U, cfg_total, xhci_ctl_buf) != 0) {
        return;
    }

    /* 全インタフェースを走査 (複合デバイスの HID Boot Keyboard / CDC-ACM / Hub に対応) */
    {
        int cur_if = -1;
        int cur_is_kbd = 0;
        int cur_is_cdc_data = 0;
        pos = 0U;
        while (pos + 2U <= cfg_total) {
            uint8_t dlen = xhci_ctl_buf[pos];
            uint8_t dtype = xhci_ctl_buf[pos + 1U];
            if (dlen < 2U || pos + dlen > cfg_total) {
                break;
            }
            if (dtype == 0x04U && dlen >= 9U) { /* Interface Descriptor */
                uint8_t icls = xhci_ctl_buf[pos + 5U];
                uint8_t isub = xhci_ctl_buf[pos + 6U];
                uint8_t ipro = xhci_ctl_buf[pos + 7U];
                cur_if = (int)xhci_ctl_buf[pos + 2U];
                cur_is_kbd = (icls == 0x03U && isub == 0x01U && ipro == 0x01U);
                cur_is_cdc_data = (icls == 0x0AU);
                if (icls == 0x02U && isub == 0x02U && cdc_comm_if < 0) {
                    cdc_comm_if = cur_if; /* USB CDC-ACM Comm Interface */
                }
                if (icls == 0x09U) {
                    is_hub = 1;
                }
                if (slot >= 2U) {
                    kputs("xhci: if=");
                    kput_dec((uint64_t)cur_if);
                    kputs(" cls=");
                    kput_dec(icls);
                    kputc('/');
                    kput_dec(isub);
                    kputc('/');
                    kput_dec(ipro);
                    kputc('\n');
                }
            } else if (dtype == 0x05U && dlen >= 7U) {
                uint8_t ep_addr = xhci_ctl_buf[pos + 2U];
                uint8_t ep_attr = xhci_ctl_buf[pos + 3U];
                uint16_t ep_mps = (uint16_t)xhci_ctl_buf[pos + 4U] |
                                  ((uint16_t)xhci_ctl_buf[pos + 5U] << 8);
                /* Interrupt IN (bmAttributes & 3 == 3, addr & 0x80) */
                if ((cur_is_kbd || is_hub) &&
                    (ep_addr & 0x80U) != 0U && (ep_attr & 0x03U) == 0x03U) {
                    if (cur_is_kbd && kbd_if < 0) {
                        kbd_if = cur_if;
                        kbd_ep = ep_addr & 0x0FU;
                        kbd_mps = (ep_mps < 8U) ? 8U : ep_mps;
                        kbd_ival = xhci_ctl_buf[pos + 6U];
                    } else if (is_hub && hub_ep == 0U) {
                        hub_ep = ep_addr & 0x0FU;
                        hub_mps = (ep_mps == 0U) ? 1U : ep_mps;
                        hub_ival = xhci_ctl_buf[pos + 6U];
                    }
                }
                /* Bulk IN / OUT for CDC Data Interface (bmAttributes & 3 == 2) */
                if (cur_is_cdc_data && (ep_attr & 0x03U) == 0x02U) {
                    uint8_t ep_num = ep_addr & 0x0FU;
                    if ((ep_addr & 0x80U) != 0U && cdc_in_ep == 0U) {
                        cdc_in_ep = ep_num;
                        cdc_in_mps = (ep_mps == 0U) ? 64U : ep_mps;
                    } else if ((ep_addr & 0x80U) == 0U && cdc_out_ep == 0U) {
                        cdc_out_ep = ep_num;
                        cdc_out_mps = (ep_mps == 0U) ? 64U : ep_mps;
                    }
                }
            }
            pos += dlen;
        }
    }

    if (kbd_if >= 0 && kbd_ep >= 1U && kbd_ep <= 15U) {
        int ki;
        struct xhci_kbd_dev *k = 0;
        for (ki = 0; ki < XHCI_MAX_KBDS; ki++) {
            if (!xhci_kbds[ki].active) {
                k = &xhci_kbds[ki];
                break;
            }
        }
        if (k == 0) {
            return;
        }
        /* SET_CONFIGURATION (USB 2.0 §9.4.7) */
        if (xhci_ctrl_xfer(slot, 0x00U, 0x09U, (uint16_t)cfg_val, 0U, 0U, 0) != 0) {
            return;
        }
        /* HID SET_PROTOCOL(Boot = 0) (HID 1.11 §7.2.5)
         * ※ SET_IDLE(0) は実機 Google Inc. Hammer で CC=6 (STALL) となり
         *    EP0 が Halted になるため送らない (HID 1.11 §7.2.4: 任意コマンド)。 */
        {
            int sp_rc = xhci_ctrl_xfer(slot, 0x21U, 0x0BU, 0U, (uint16_t)kbd_if, 0U, 0);
            kputs("xhci: hid if=");
            kput_dec((uint64_t)kbd_if);
            kputs(" mps=");
            kput_dec(kbd_mps);
            kputs(" ival=");
            kput_dec(kbd_ival);
            kputs(" sp=");
            kput_dec((uint64_t)(sp_rc < 0 ? -sp_rc : sp_rc));
            kputc('\n');
        }

        /* Configure Endpoint Command for Interrupt IN (xHCI §4.6.6, §6.2.3) */
        memset(k, 0, sizeof(*k));
        k->slot_id = slot;
        k->dci = (uint32_t)kbd_ep * 2U + 1U;
        k->mps = kbd_mps;
        k->iface = (uint16_t)kbd_if;
        k->ring_idx = 0U;
        k->ring_cycle = 1U;
        dma_clean(k->ring, sizeof(k->ring));

        dma_inv(xhci_dev_ctx[slot], sizeof(xhci_dev_ctx[slot]));
        memset(xhci_input_ctx, 0, sizeof(xhci_input_ctx));
        icc = ictx_at(0U);
        sc = ictx_at(1U);
        memcpy(sc, dctx_at(slot, 0U), xhci_ctx_size);
        sc[3] = 0U; /* xHCI §6.2.2.2: Input Slot Context DW3 は 0 */
        /* Context Entries を max(既存, dci) へ更新 */
        {
            uint32_t ce = (sc[0] >> 27) & 0x1FU;
            if (k->dci > ce) {
                sc[0] = (sc[0] & ~(0x1FU << 27)) | (k->dci << 27);
            }
        }
        icc[1] = (1U << 0) | (1U << k->dci);
        {
            uint32_t *epc = ictx_at(1U + k->dci);
            uint32_t ival = xhci_calc_interval(speed, kbd_ival);
            uint64_t trdp = (uint64_t)(uintptr_t)k->ring | 1ULL;
            epc[0] = (ival & 0xFFU) << 16;
            epc[1] = (3U << 1) | (7U << 3) | ((uint32_t)kbd_mps << 16); /* CErr=3, Interrupt IN */
            epc[2] = (uint32_t)(trdp & 0xFFFFFFFFULL);
            epc[3] = (uint32_t)(trdp >> 32);
            epc[4] = (uint32_t)kbd_mps | ((uint32_t)kbd_mps << 16); /* AvgTRBLen=mps, MaxESIT=mps */
        }
        dma_clean(xhci_input_ctx, (uint64_t)xhci_ctx_size * (k->dci + 2U));

        if (xhci_cmd((uint64_t)(uintptr_t)xhci_input_ctx, 0U,
                     TRB_CTRL_TYPE(TRB_TYPE_CONFIG_EP) | TRB_CTRL_SLOT(slot), 0) != 0) {
            kputs("xhci: kbd config_ep failed slot=");
            kput_dec(slot);
            kputc('\n');
            return;
        }
        k->active = 1;
        /* TRB 投入は全ポート列挙完了後に一括で行う (後続ポートの制御転送中に
         * Event Ring から初回 HID イベントが捨てられるのを防ぐ) */
        kputs("xhci: usb hid keyboard ready (slot ");
        kput_dec(slot);
        kputs(", ep ");
        kput_dec(kbd_ep);
        kputs(", port ");
        kput_dec(root_port);
        if (route != 0U) {
            kputs(".");
            kput_dec(route);
        }
        kputs(")\n");
        return;
    }

    /* USB-IF CDC-ACM 仮想シリアル (USB CDC 1.2 / PSTN 1.2 / xHCI §4.6.6 Bulk IN+OUT) */
    if (!xhci_cdc.active && cdc_comm_if >= 0 &&
        cdc_in_ep >= 1U && cdc_in_ep <= 15U &&
        cdc_out_ep >= 1U && cdc_out_ep <= 15U) {
        struct xhci_cdc_dev *c = &xhci_cdc;
        uint32_t dci_out = (uint32_t)cdc_out_ep * 2U;
        uint32_t dci_in = (uint32_t)cdc_in_ep * 2U + 1U;
        uint32_t max_dci = (dci_in > dci_out) ? dci_in : dci_out;
        uint32_t *epc_out, *epc_in;
        uint64_t tx_trdp, rx_trdp;
        uint32_t ce;

        if (xhci_ctrl_xfer(slot, 0x00U, 0x09U, (uint16_t)cfg_val, 0U, 0U, 0) != 0) {
            return;
        }
        /* SET_LINE_CODING (115200 bps, 8N1: CDC PSTN 1.2 §6.3.10) */
        xhci_ctl_buf[0] = 0x00U;
        xhci_ctl_buf[1] = 0xC2U;
        xhci_ctl_buf[2] = 0x01U;
        xhci_ctl_buf[3] = 0x00U;
        xhci_ctl_buf[4] = 0x00U; /* 1 stop bit */
        xhci_ctl_buf[5] = 0x00U; /* no parity */
        xhci_ctl_buf[6] = 0x08U; /* 8 data bits */
        (void)xhci_ctrl_xfer(slot, 0x21U, 0x20U, 0U, (uint16_t)cdc_comm_if, 7U, xhci_ctl_buf);
        /* SET_CONTROL_LINE_STATE (DTR=1 | RTS=1: CDC PSTN 1.2 §6.3.12) */
        (void)xhci_ctrl_xfer(slot, 0x21U, 0x22U, 0x0003U, (uint16_t)cdc_comm_if, 0U, 0);

        memset(c, 0, sizeof(*c));
        c->slot_id = slot;
        c->dci_in = dci_in;
        c->dci_out = dci_out;
        c->mps_in = cdc_in_mps;
        c->mps_out = cdc_out_mps;
        c->tx_cycle = 1U;
        c->rx_cycle = 1U;
        dma_clean(c->tx_ring, sizeof(c->tx_ring));
        dma_clean(c->rx_ring, sizeof(c->rx_ring));

        dma_inv(xhci_dev_ctx[slot], sizeof(xhci_dev_ctx[slot]));
        memset(xhci_input_ctx, 0, sizeof(xhci_input_ctx));
        icc = ictx_at(0U);
        sc = ictx_at(1U);
        memcpy(sc, dctx_at(slot, 0U), xhci_ctx_size);
        sc[3] = 0U;
        ce = (sc[0] >> 27) & 0x1FU;
        if (max_dci > ce) {
            sc[0] = (sc[0] & ~(0x1FU << 27)) | (max_dci << 27);
        }
        icc[1] = (1U << 0) | (1U << dci_out) | (1U << dci_in);

        epc_out = ictx_at(1U + dci_out);
        tx_trdp = (uint64_t)(uintptr_t)c->tx_ring | 1ULL;
        epc_out[0] = 0U;
        epc_out[1] = (3U << 1) | (2U << 3) | ((uint32_t)cdc_out_mps << 16); /* CErr=3, Bulk OUT */
        epc_out[2] = (uint32_t)(tx_trdp & 0xFFFFFFFFULL);
        epc_out[3] = (uint32_t)(tx_trdp >> 32);
        epc_out[4] = 64U;

        epc_in = ictx_at(1U + dci_in);
        rx_trdp = (uint64_t)(uintptr_t)c->rx_ring | 1ULL;
        epc_in[0] = 0U;
        epc_in[1] = (3U << 1) | (6U << 3) | ((uint32_t)cdc_in_mps << 16); /* CErr=3, Bulk IN */
        epc_in[2] = (uint32_t)(rx_trdp & 0xFFFFFFFFULL);
        epc_in[3] = (uint32_t)(rx_trdp >> 32);
        epc_in[4] = 64U;

        dma_clean(xhci_input_ctx, (uint64_t)xhci_ctx_size * (max_dci + 2U));
        if (xhci_cmd((uint64_t)(uintptr_t)xhci_input_ctx, 0U,
                     TRB_CTRL_TYPE(TRB_TYPE_CONFIG_EP) | TRB_CTRL_SLOT(slot), 0) != 0) {
            kputs("xhci: cdc config_ep failed slot=");
            kput_dec(slot);
            kputc('\n');
            return;
        }
        kputs("xhci: usb cdc-acm serial ready (slot ");
        kput_dec(slot);
        kputs(", in ep ");
        kput_dec(cdc_in_ep);
        kputs(", out ep ");
        kput_dec(cdc_out_ep);
        kputs(")\n");
        c->active = 1;
        return;
    }

    if (is_hub && hub_depth > 0 && cfg_val != 0U) {
        enumerate_hub(slot, root_port, speed, route, tier,
                      parent_hub_slot, parent_port, hub_depth - 1,
                      cfg_val, hub_ep, hub_mps, hub_ival);
    }
}

/* 多段 USB 2.0 ハブの配下ポートを走査してキーボード / CDC-ACM を検出 (USB 2.0 §11.24 / xHCI §6.2.2) */
static void enumerate_hub(uint32_t hub_slot, uint32_t hub_root_port,
                          uint32_t hub_speed, uint32_t hub_route,
                          uint32_t hub_tier, uint32_t hub_tt_slot,
                          uint32_t hub_tt_port, int hub_depth,
                          uint8_t cfg_val, uint8_t hub_ep,
                          uint16_t hub_mps, uint8_t hub_ival)
{
    uint32_t nports, p, ttt;
    uint32_t *icc, *sc;

    if (xhci_ctrl_xfer(hub_slot, 0x00U, 0x09U, (uint16_t)cfg_val, 0U, 0U, 0) != 0) {
        return;
    }
    /* GET_DESCRIPTOR (Hub = 0x29, USB 2.0 §11.24.2.5) */
    if (xhci_ctrl_xfer(hub_slot, 0xA0U, 0x06U, 0x2900U, 0U, 8U, xhci_ctl_buf) != 0) {
        return;
    }
    nports = xhci_ctl_buf[2];
    ttt = (uint32_t)((xhci_ctl_buf[3] >> 5) & 3U); /* wHubCharacteristics[6:5] */
    kputs("xhci: hub slot=");
    kput_dec(hub_slot);
    kputs(" tier=");
    kput_dec(hub_tier);
    kputs(" nports=");
    kput_dec(nports);
    kputs(" ep=");
    kput_dec(hub_ep);
    kputs(" ttt=");
    kput_dec(ttt);
    kputc('\n');
    if (nports == 0U) {
        return;
    }
    if (nports > 8U) {
        nports = 8U; /* 自前判断: 上限 8 ポート */
    }
    if (xhci_hub_info_count < XHCI_MAX_HUBS) {
        xhci_hubs[xhci_hub_info_count].slot_id = hub_slot;
        xhci_hubs[xhci_hub_info_count].tier = hub_tier;
        xhci_hubs[xhci_hub_info_count].nports = nports;
        xhci_hub_info_count++;
    }

    /* Slot Context の Hub=1 / ポート数 / TTT とハブ Interrupt IN EP を同時設定
     * (xHCI §4.6.6 / §6.2.2: 厳格な実機コントローラでも deconfigure 扱いされない) */
    dma_inv(xhci_dev_ctx[hub_slot], sizeof(xhci_dev_ctx[hub_slot]));
    memset(xhci_input_ctx, 0, sizeof(xhci_input_ctx));
    icc = ictx_at(0U);
    sc = ictx_at(1U);
    memcpy(sc, dctx_at(hub_slot, 0U), xhci_ctx_size);
    sc[3] = 0U;
    sc[0] |= (1U << 26); /* Hub = 1 */
    sc[1] = (sc[1] & 0x00FFFFFFU) | (nports << 24);
    if (hub_speed == 3U) {
        sc[2] = (sc[2] & ~(3U << 16)) | (ttt << 16); /* High-Speed Hub TT Think Time */
    }
    icc[1] = (1U << 0);
    if (hub_ep >= 1U && hub_ep <= 15U && xhci_hub_count < XHCI_MAX_HUBS) {
        struct xhci_trb *hring = xhci_hub_rings[xhci_hub_count++];
        uint32_t hub_dci = (uint32_t)hub_ep * 2U + 1U;
        uint32_t *epc = ictx_at(1U + hub_dci);
        uint32_t ce = (sc[0] >> 27) & 0x1FU;
        uint32_t ival = xhci_calc_interval(hub_speed, hub_ival);
        uint64_t trdp;
        memset(hring, 0, sizeof(xhci_hub_rings[0]));
        dma_clean(hring, sizeof(xhci_hub_rings[0]));
        trdp = (uint64_t)(uintptr_t)hring | 1ULL;
        if (hub_dci > ce) {
            sc[0] = (sc[0] & ~(0x1FU << 27)) | (hub_dci << 27);
        }
        icc[1] |= (1U << hub_dci);
        epc[0] = (ival & 0xFFU) << 16;
        epc[1] = (3U << 1) | (7U << 3) | ((uint32_t)hub_mps << 16);
        epc[2] = (uint32_t)(trdp & 0xFFFFFFFFULL);
        epc[3] = (uint32_t)(trdp >> 32);
        epc[4] = (uint32_t)hub_mps | ((uint32_t)hub_mps << 16);
        dma_clean(xhci_input_ctx, (uint64_t)xhci_ctx_size * (hub_dci + 2U));
    } else {
        dma_clean(xhci_input_ctx, (uint64_t)xhci_ctx_size * 2ULL);
    }
    {
        int hrc = xhci_cmd((uint64_t)(uintptr_t)xhci_input_ctx, 0U,
                           TRB_CTRL_TYPE(TRB_TYPE_CONFIG_EP) | TRB_CTRL_SLOT(hub_slot), 0);
        if (hrc != 0) {
            kputs("xhci: hub config_ep rc=");
            kput_dec((uint64_t)(hrc < 0 ? -hrc : hrc));
            kputc('\n');
        }
    }

    for (p = 1U; p <= nports; p++) {
        /* SET_FEATURE(PORT_POWER = 8) */
        (void)xhci_ctrl_xfer(hub_slot, 0x23U, 0x03U, 8U, (uint16_t)p, 0U, 0);
    }
    delay_ms(200U); /* USB 2.0 §11.23.2.1 bPwrOn2PwrGood + T_ATTDB 待ち */

    for (p = 1U; p <= nports; p++) {
        uint16_t pst;
        uint32_t dspeed;
        uint32_t parent_s = 0U, parent_p = 0U;
        uint32_t p4 = (p > 15U) ? 15U : p;
        uint32_t child_route = (hub_tier < 5U) ? (hub_route | (p4 << (hub_tier * 4U))) : hub_route;
        uint32_t tries;

        if (xhci_ctrl_xfer(hub_slot, 0xA3U, 0x00U, 0U, (uint16_t)p, 4U, xhci_ctl_buf) != 0) {
            continue;
        }
        pst = (uint16_t)xhci_ctl_buf[0] | ((uint16_t)xhci_ctl_buf[1] << 8);
        kputs("xhci: hub p=");
        kput_dec(p);
        kputs(" st=");
        kput_hex(pst);
        kputc('\n');
        if ((pst & 0x0001U) == 0U) { /* PORT_CONNECTION */
            continue;
        }
        /* SET_FEATURE(PORT_RESET = 4) */
        if (xhci_ctrl_xfer(hub_slot, 0x23U, 0x03U, 4U, (uint16_t)p, 0U, 0) != 0) {
            continue;
        }
        for (tries = 0U; tries < 20U; tries++) {
            delay_ms(10U);
            if (xhci_ctrl_xfer(hub_slot, 0xA3U, 0x00U, 0U, (uint16_t)p, 4U, xhci_ctl_buf) != 0) {
                break;
            }
            pst = (uint16_t)xhci_ctl_buf[0] | ((uint16_t)xhci_ctl_buf[1] << 8);
            if ((pst & 0x0010U) == 0U && (pst & 0x0002U) != 0U) {
                break; /* Reset 完了 & Enabled */
            }
        }
        /* CLEAR_FEATURE(C_PORT_RESET = 20, C_PORT_CONNECTION = 16) */
        (void)xhci_ctrl_xfer(hub_slot, 0x23U, 0x01U, 20U, (uint16_t)p, 0U, 0);
        (void)xhci_ctrl_xfer(hub_slot, 0x23U, 0x01U, 16U, (uint16_t)p, 0U, 0);
        delay_ms(20U); /* USB 2.0 §7.1.7.3 T_RSTRCY (最低 10 ms) */
        kputs("xhci: hub p=");
        kput_dec(p);
        kputs(" post-reset st=");
        kput_hex(pst);
        kputc('\n');
        if ((pst & 0x0002U) == 0U) {
            continue;
        }
        if ((pst & 0x0200U) != 0U) {
            dspeed = 2U; /* Low Speed */
        } else if ((pst & 0x0400U) != 0U) {
            dspeed = 3U; /* High Speed */
        } else {
            dspeed = 1U; /* Full Speed */
        }
        /* xHCI §6.2.2.1: FS/LS デバイスは直近の上流 HS ハブを TT として設定 */
        if (dspeed == 1U || dspeed == 2U) {
            if (hub_speed == 3U) {
                parent_s = hub_slot;
                parent_p = p;
            } else {
                parent_s = hub_tt_slot;
                parent_p = hub_tt_port;
            }
        }
        enumerate_device(hub_root_port, dspeed, child_route, hub_tier + 1U,
                         parent_s, parent_p, hub_depth);
    }
}

/* ---- PCIe ECAM 経由の xHCI 検出 (QEMU virt 検証用、PCIe Base Spec §7.2.2) ---- */

static uint64_t find_pci_xhci(void)
{
    uint32_t dev, fn;
    uint64_t ecam = boot_pci_ecam_base;
    uint64_t mmio_alloc = boot_pci_mmio_base;

    if (ecam == 0ULL || mmio_alloc == 0ULL) {
        return 0ULL;
    }
    vm_map_device(ecam);

    for (dev = 0U; dev < 32U; dev++) {
        for (fn = 0U; fn < 8U; fn++) {
            uint64_t cfg = ecam + ((uint64_t)dev << 15) + ((uint64_t)fn << 12);
            uint32_t id = mmio_r32(cfg + 0x00ULL);
            uint32_t cls;
            if ((id & 0xFFFFU) == 0xFFFFU) {
                if (fn == 0U) {
                    break;
                }
                continue;
            }
            cls = mmio_r32(cfg + 0x08ULL);
            /* Class 0x0C (Serial Bus), Subclass 0x03 (USB), ProgIF 0x30 (xHCI) */
            if (((cls >> 24) & 0xFFU) == 0x0CU &&
                ((cls >> 16) & 0xFFU) == 0x03U &&
                ((cls >> 8) & 0xFFU) == 0x30U) {
                uint32_t bar0 = mmio_r32(cfg + 0x10ULL);
                uint64_t base;
                int is64 = ((bar0 & 0x06U) == 0x04U);
                if ((bar0 & ~0xFU) != 0U) {
                    base = (uint64_t)(bar0 & ~0xFU);
                } else {
                    /* 未割当なら PCI MMIO32 窓へ 64KB 整列で割り当て (自前判断) */
                    base = (mmio_alloc + 0xFFFFULL) & ~0xFFFFULL;
                    mmio_w32(cfg + 0x10ULL, (uint32_t)base);
                    if (is64) {
                        mmio_w32(cfg + 0x14ULL, 0U);
                    }
                }
                /* PCI Command: Memory Space (bit1) + Bus Master (bit2) 有効化 */
                {
                    uint32_t cmd = mmio_r32(cfg + 0x04ULL);
                    mmio_w32(cfg + 0x04ULL, cmd | 0x06U);
                }
                kputs("xhci: pci ");
                kput_dec(dev);
                kputc('.');
                kput_dec(fn);
                kputs(" bar0 ");
                kput_hex(base);
                kputc('\n');
                return base;
            }
            if (fn == 0U && ((mmio_r32(cfg + 0x0CULL) >> 16) & 0x80U) == 0U) {
                break; /* 単機能デバイス */
            }
        }
    }
    return 0ULL;
}

/* ---- xHCI ホストコントローラ初期化 (Intel xHCI Rev 1.2 §4.2) ---- */

void xhci_init(void)
{
    uint64_t base = boot_xhci_base;
    uint32_t caplen, hcs1, hcs2, hcc1, dboff, rtsoff;
    uint32_t max_sp, i, port;
    uint64_t deadline;

    xhci_ready = 0;
    memset(xhci_kbds, 0, sizeof(xhci_kbds));
    memset(&xhci_cdc, 0, sizeof(xhci_cdc));
    xhci_hub_count = 0U;
    xhci_hub_info_count = 0U;
    kbd_char_head = 0U;
    kbd_char_tail = 0U;
    cdc_rx_head = 0U;
    cdc_rx_tail = 0U;
    cdc_tx_len = 0U;
    cdc_tx_busy = 0;

    if (base == 0ULL) {
        base = find_pci_xhci();
    }
    if (base == 0ULL) {
        return;
    }
    if (base >= 0x40000000ULL) {
        vm_map_device(base);
    }

    xhci_cap_base = base;
    caplen = mmio_r32(base + XHCI_CAP_CAPLENGTH) & 0xFFU;
    if (caplen < 0x20U || caplen > 0x100U) {
        kputs("xhci: invalid caplength\n");
        return;
    }
    hcs1 = mmio_r32(base + XHCI_CAP_HCSPARAMS1);
    hcs2 = mmio_r32(base + XHCI_CAP_HCSPARAMS2);
    hcc1 = mmio_r32(base + XHCI_CAP_HCCPARAMS1);
    dboff = mmio_r32(base + XHCI_CAP_DBOFF) & ~0x3U;
    rtsoff = mmio_r32(base + XHCI_CAP_RTSOFF) & ~0x1FU;

    xhci_op_base = base + (uint64_t)caplen;
    xhci_db_base = base + (uint64_t)dboff;
    xhci_rt_base = base + (uint64_t)rtsoff;
    xhci_ctx_size = ((hcc1 & (1U << 2)) != 0U) ? 64U : 32U;
    xhci_max_slots = hcs1 & 0xFFU;
    if (xhci_max_slots > XHCI_MAX_SLOTS) {
        xhci_max_slots = XHCI_MAX_SLOTS;
    }
    xhci_max_ports = (hcs1 >> 24) & 0xFFU;

    kputs("xhci: mmio ");
    kput_hex(base);
    kputs(" ports=");
    kput_dec(xhci_max_ports);
    kputs(" slots=");
    kput_dec(xhci_max_slots);
    kputs(" csz=");
    kput_dec(xhci_ctx_size);
    kputc('\n');

    /* 1. コントローラ停止 (USBCMD.RS = 0 → USBSTS.HCH = 1) */
    mmio_w32(xhci_op_base + XHCI_OP_USBCMD,
             mmio_r32(xhci_op_base + XHCI_OP_USBCMD) & ~USBCMD_RS);
    deadline = timer_now() + (timer_freq() / 5ULL); /* 200 ms */
    while ((mmio_r32(xhci_op_base + XHCI_OP_USBSTS) & USBSTS_HCH) == 0U) {
        if (timer_now() >= deadline) {
            kputs("xhci: halt timeout\n");
            return;
        }
    }

    /* 2. ホストコントローラリセット (USBCMD.HCRST = 1 → HCRST=0 & CNR=0) */
    mmio_w32(xhci_op_base + XHCI_OP_USBCMD, USBCMD_HCRST);
    deadline = timer_now() + timer_freq(); /* 1000 ms */
    while ((mmio_r32(xhci_op_base + XHCI_OP_USBCMD) & USBCMD_HCRST) != 0U ||
           (mmio_r32(xhci_op_base + XHCI_OP_USBSTS) & USBSTS_CNR) != 0U) {
        if (timer_now() >= deadline) {
            kputs("xhci: reset timeout\n");
            return;
        }
    }

    /* 3. MaxSlotsEn / DCBAA / Scratchpad バッファ設定 (§4.2) */
    mmio_w32(xhci_op_base + XHCI_OP_CONFIG, xhci_max_slots);
    memset(xhci_dcbaa, 0, sizeof(xhci_dcbaa));
    max_sp = (((hcs2 >> 21) & 0x1FU) << 5) | ((hcs2 >> 27) & 0x1FU);
    if (max_sp > 0U) {
        if (max_sp > XHCI_MAX_SCRATCH) {
            max_sp = XHCI_MAX_SCRATCH;
        }
        memset(xhci_scratch_arr, 0, sizeof(xhci_scratch_arr));
        for (i = 0U; i < max_sp; i++) {
            uint64_t pa = page_alloc();
            if (pa == 0ULL) {
                kputs("xhci: scratchpad alloc failed\n");
                return;
            }
            memset((void *)(uintptr_t)pa, 0, 4096U);
            dma_clean((void *)(uintptr_t)pa, 4096U);
            xhci_scratch_arr[i] = pa;
        }
        dma_clean(xhci_scratch_arr, sizeof(xhci_scratch_arr));
        xhci_dcbaa[0] = (uint64_t)(uintptr_t)xhci_scratch_arr;
    }
    dma_clean(xhci_dcbaa, sizeof(xhci_dcbaa));
    mmio_w64(xhci_op_base + XHCI_OP_DCBAAP, (uint64_t)(uintptr_t)xhci_dcbaa);

    /* 4. Command Ring 初期化 (§4.2) */
    memset(xhci_cmd_ring, 0, sizeof(xhci_cmd_ring));
    dma_clean(xhci_cmd_ring, sizeof(xhci_cmd_ring));
    cmd_enq = 0U;
    cmd_cycle = 1U;
    mmio_w64(xhci_op_base + XHCI_OP_CRCR,
             (uint64_t)(uintptr_t)xhci_cmd_ring | 1ULL);

    /* 5. Interrupter 0 Event Ring 初期化 (ポーリング運用のため IMAN.IE = 0) */
    memset(xhci_evt_ring, 0, sizeof(xhci_evt_ring));
    dma_clean(xhci_evt_ring, sizeof(xhci_evt_ring));
    evt_deq = 0U;
    evt_cycle = 1U;
    xhci_erst[0].ring_base = (uint64_t)(uintptr_t)xhci_evt_ring;
    xhci_erst[0].ring_size = XHCI_EVT_RING_LEN;
    xhci_erst[0].rsvd = 0U;
    dma_clean(xhci_erst, sizeof(xhci_erst));

    mmio_w32(xhci_rt_base + XHCI_IR0_OFF + XHCI_IR_ERSTSZ, 1U);
    mmio_w64(xhci_rt_base + XHCI_IR0_OFF + XHCI_IR_ERDP,
             (uint64_t)(uintptr_t)xhci_evt_ring | ERDP_EHB);
    mmio_w64(xhci_rt_base + XHCI_IR0_OFF + XHCI_IR_ERSTBA,
             (uint64_t)(uintptr_t)xhci_erst);
    mmio_w32(xhci_rt_base + XHCI_IR0_OFF + XHCI_IR_IMAN, 1U); /* IP=1 (RW1C) クリア, IE=0 */
    mmio_w32(xhci_op_base + XHCI_OP_USBSTS, (1U << 3));       /* USBSTS.EINT (RW1C) クリア */

    /* 6. コントローラ起動 (USBCMD.RS = 1 → USBSTS.HCH = 0) */
    mmio_w32(xhci_op_base + XHCI_OP_USBCMD, USBCMD_RS);
    deadline = timer_now() + (timer_freq() / 5ULL);
    while ((mmio_r32(xhci_op_base + XHCI_OP_USBSTS) & USBSTS_HCH) != 0U) {
        if (timer_now() >= deadline) {
            kputs("xhci: start timeout\n");
            return;
        }
    }

    xhci_ready = 1;

    /* ルートポートの Port Power (PORTSC.PP = bit9, xHCI §4.19.4 / §5.4.8) を有効化。
     * 実機 MT8183 等では HCRST 後に PP=0 (psc=0x1c0) となるため、PP=1 を立てて
     * 接続デバイス (内蔵ハブ 05e3:0610 等) の給電と CCS 立ち上がりを待つ。 */
    {
        int powered = 0;
        for (port = 1U; port <= xhci_max_ports; port++) {
            uint64_t psc_addr = xhci_op_base + XHCI_OP_PORTSC_BASE +
                                (uint64_t)(port - 1U) * 0x10ULL;
            uint32_t psc = mmio_r32(psc_addr);
            if ((psc & PORTSC_PP) == 0U) {
                mmio_w32(psc_addr, PORTSC_PP);
                powered = 1;
            }
        }
        if (powered) {
            delay_ms(150U); /* USB 2.0 §7.1.7.3 給電安定 + デバウンス待ち */
            deadline = timer_now() + (timer_freq() / 2ULL); /* 最大 +500 ms */
            while (timer_now() < deadline) {
                int any_ccs = 0;
                for (port = 1U; port <= xhci_max_ports; port++) {
                    uint64_t psc_addr = xhci_op_base + XHCI_OP_PORTSC_BASE +
                                        (uint64_t)(port - 1U) * 0x10ULL;
                    if ((mmio_r32(psc_addr) & PORTSC_CCS) != 0U) {
                        any_ccs = 1;
                    }
                }
                if (any_ccs) {
                    break;
                }
                delay_ms(10U);
            }
        } else {
            delay_ms(50U);
        }
    }

    /* 7. 全ルートポートを走査して接続済みキーボード・ハブを列挙 (§4.3) */
    for (port = 1U; port <= xhci_max_ports; port++) {
        uint64_t psc_addr = xhci_op_base + XHCI_OP_PORTSC_BASE +
                            (uint64_t)(port - 1U) * 0x10ULL;
        uint32_t psc = mmio_r32(psc_addr);
        uint32_t speed;

        kputs("xhci: port ");
        kput_dec(port);
        kputs(" psc=");
        kput_hex(psc);
        kputc('\n');
        if ((psc & PORTSC_CCS) == 0U) {
            continue;
        }
        /* USB 2.0 ポート (PED=0) は Port Reset を発行 (PP 保持、PED/RW1C を立てない) */
        if ((psc & PORTSC_PED) == 0U) {
            mmio_w32(psc_addr, (psc & PORTSC_PP) | PORTSC_PR);
            deadline = timer_now() + (timer_freq() / 5ULL); /* 200 ms */
            while (timer_now() < deadline) {
                psc = mmio_r32(psc_addr);
                if ((psc & PORTSC_PR) == 0U && (psc & PORTSC_PED) != 0U) {
                    break;
                }
            }
            /* PRC / CSC などの変更ビットをクリア (PP 保持、PED=0) */
            mmio_w32(psc_addr, (psc & PORTSC_PP) | (psc & PORTSC_RW1C_MASK));
            delay_ms(50U); /* USB 2.0 §7.1.7.3 T_RSTRCY (最低 10 ms、余裕を見て 50 ms) */
            psc = mmio_r32(psc_addr);
            kputs("xhci: port ");
            kput_dec(port);
            kputs(" post-reset psc=");
            kput_hex(psc);
            kputc('\n');
        }
        if ((psc & PORTSC_PED) == 0U) {
            continue;
        }
        speed = (psc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT;
        enumerate_device(port, speed, 0U, 0U, 0U, 0U, 2);
    }

    if (!xhci_kbd_present()) {
        kputs("xhci: no usb hid keyboard found\n");
    } else {
        /* 全ポート列挙完了後に各キーボードの Interrupt IN TRB を開始 */
        for (i = 0U; i < XHCI_MAX_KBDS; i++) {
            if (xhci_kbds[i].active) {
                kbd_queue_trb(&xhci_kbds[i]);
            }
        }
    }
    if (xhci_cdc.active) {
        cdc_queue_in_trb();
    }
}

int xhci_kbd_present(void)
{
    int i;
    for (i = 0; i < XHCI_MAX_KBDS; i++) {
        if (xhci_kbds[i].active) {
            return 1;
        }
    }
    return 0;
}

static int xhci_evt_log_budget = 16;
static int xhci_diag_got_evt;
static uint64_t xhci_gr_next_tick;
static uint32_t xhci_gr_polls;
static uint32_t xhci_gr_errs;

int xhci_diag_evt_seen(void)
{
    return xhci_diag_got_evt;
}

/* 実機切り分け用: Slot/EP2 の Device Context 状態と HID GET_REPORT (HID 1.11 §7.2.1) を確認 */
void xhci_diag_dump(void)
{
    int i;
    for (i = 0; i < XHCI_MAX_KBDS; i++) {
        struct xhci_kbd_dev *k = &xhci_kbds[i];
        uint32_t *sc, *epc;
        uint64_t trdp;
        int grc;
        if (!k->active) {
            continue;
        }
        dma_inv(xhci_dev_ctx[k->slot_id], sizeof(xhci_dev_ctx[k->slot_id]));
        sc = dctx_at(k->slot_id, 0U);
        epc = dctx_at(k->slot_id, k->dci);
        trdp = (uint64_t)epc[2] | ((uint64_t)epc[3] << 32);
        kputs("xhci-diag: slot=");
        kput_dec(k->slot_id);
        kputs(" sstate=");
        kput_dec((sc[3] >> 27) & 0x1FU);
        kputs(" addr=");
        kput_dec(sc[3] & 0xFFU);
        kputs(" ep=");
        kput_dec(k->dci);
        kputs(" epst=");
        kput_dec(epc[0] & 7U);
        kputs(" trdp=");
        kput_hex(trdp);
        kputs(" ring=");
        kput_hex((uint64_t)(uintptr_t)k->ring);
        kputs(" gr=");
        kput_dec(xhci_gr_polls);
        kputc('/');
        kput_dec(xhci_gr_errs);
        kputc('\n');

        /* HID GET_REPORT (Input Report, Report ID=0, HID 1.11 §7.2.1) */
        grc = xhci_ctrl_xfer(k->slot_id, 0xA1U, 0x01U, 0x0100U, k->iface, (uint16_t)k->mps, xhci_ctl_buf);
        kputs("xhci-diag: get_report rc=");
        kput_dec((uint64_t)(grc < 0 ? -grc : grc));
        if (grc == 0) {
            uint64_t r64 = (uint64_t)xhci_ctl_buf[0] |
                           ((uint64_t)xhci_ctl_buf[1] << 8) |
                           ((uint64_t)xhci_ctl_buf[2] << 16) |
                           ((uint64_t)xhci_ctl_buf[3] << 24) |
                           ((uint64_t)xhci_ctl_buf[4] << 32) |
                           ((uint64_t)xhci_ctl_buf[5] << 40) |
                           ((uint64_t)xhci_ctl_buf[6] << 48) |
                           ((uint64_t)xhci_ctl_buf[7] << 56);
            kputs(" raw=");
            kput_hex(r64);
            kputs(" b8=");
            kput_hex(xhci_ctl_buf[8]);
        }
        kputc('\n');
    }
}

static void xhci_dispatch_event(const struct xhci_trb *ev)
{
    uint32_t etype = (ev->ctrl >> 10) & 0x3FU;
    uint32_t slot = (ev->ctrl >> 24) & 0xFFU;
    uint32_t ep = (ev->ctrl >> 16) & 0x1FU;
    uint32_t cc = (ev->status >> 24) & 0xFFU;
    uint32_t rem = ev->status & 0x00FFFFFFU;
    if (etype == TRB_TYPE_XFER_EVT) {
        int i, matched = 0;
        if (xhci_cdc.active && slot == xhci_cdc.slot_id && ep == xhci_cdc.dci_in) {
            matched = 1;
            if (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT) {
                uint32_t got = (rem <= xhci_cdc.in_req_len) ? (xhci_cdc.in_req_len - rem) : 0U;
                uint32_t bi;
                dma_inv(xhci_cdc.rx_buf, 64U);
                for (bi = 0U; bi < got; bi++) {
                    cdc_rx_push(xhci_cdc.rx_buf[bi]);
                }
                cdc_queue_in_trb();
            }
            return;
        }
        for (i = 0; i < XHCI_MAX_KBDS; i++) {
            struct xhci_kbd_dev *k = &xhci_kbds[i];
            if (k->active && k->slot_id == slot && k->dci == ep) {
                matched = 1;
                xhci_diag_got_evt = 1;
                if (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT) {
                    dma_inv(k->report, 64U);
                    if (xhci_evt_log_budget > 0) {
                        uint64_t r64 = (uint64_t)k->report[0] |
                                       ((uint64_t)k->report[1] << 8) |
                                       ((uint64_t)k->report[2] << 16) |
                                       ((uint64_t)k->report[3] << 24) |
                                       ((uint64_t)k->report[4] << 32) |
                                       ((uint64_t)k->report[5] << 40) |
                                       ((uint64_t)k->report[6] << 48) |
                                       ((uint64_t)k->report[7] << 56);
                        xhci_evt_log_budget--;
                        kputs("xhci: kbd evt cc=");
                        kput_dec(cc);
                        kputs(" rem=");
                        kput_dec(rem);
                        kputs(" raw=");
                        kput_hex(r64);
                        kputs(" b8=");
                        kput_hex(k->report[8]);
                        kputc('\n');
                    }
                    hid_process_report(k);
                } else if (xhci_evt_log_budget > 0) {
                    xhci_evt_log_budget--;
                    kputs("xhci: kbd evt err cc=");
                    kput_dec(cc);
                    kputs(" rem=");
                    kput_dec(rem);
                    kputc('\n');
                }
                kbd_queue_trb(k);
                break;
            }
        }
        if (!matched && xhci_evt_log_budget > 0) {
            xhci_evt_log_budget--;
            kputs("xhci: other xfer slot=");
            kput_dec(slot);
            kputs(" ep=");
            kput_dec(ep);
            kputs(" cc=");
            kput_dec(cc);
            kputc('\n');
        }
    } else if (xhci_evt_log_budget > 0) {
        xhci_evt_log_budget--;
        kputs("xhci: other evt type=");
        kput_dec(etype);
        kputs(" slot=");
        kput_dec(slot);
        kputs(" cc=");
        kput_dec(cc);
        kputc('\n');
    }
}

static void xhci_poll_events(void)
{
    struct xhci_trb ev;
    int budget = 16; /* 1 回のポーリング上限 (自前判断) */

    if (!xhci_ready) {
        return;
    }
    while (budget-- > 0 && xhci_evt_pop(&ev)) {
        xhci_dispatch_event(&ev);
    }
}

/* HID 1.11 §7.2.1 GET_REPORT ポーリング (Interrupt IN 未着時のフォールバック、自前判断: 25ms 間隔) */
static void xhci_poll_get_report(void)
{
    uint64_t now;
    int i;

    if (!xhci_ready || xhci_diag_got_evt || xhci_cdc.active) {
        return;
    }
    now = timer_now();
    if (xhci_gr_next_tick != 0ULL && now < xhci_gr_next_tick) {
        return;
    }
    xhci_gr_next_tick = now + (timer_freq() / 40ULL); /* 25 ms */

    for (i = 0; i < XHCI_MAX_KBDS; i++) {
        struct xhci_kbd_dev *k = &xhci_kbds[i];
        uint32_t len, b;
        int grc, changed = 0;
        if (!k->active) {
            continue;
        }
        len = k->mps;
        if (len < 8U) {
            len = 8U;
        }
        if (len > 16U) {
            len = 16U;
        }
        grc = xhci_ctrl_xfer(k->slot_id, 0xA1U, 0x01U, 0x0100U, k->iface,
                             (uint16_t)len, xhci_ctl_buf);
        if (grc != 0) {
            xhci_gr_errs++;
            continue;
        }
        xhci_gr_polls++;
        for (b = 0U; b < len; b++) {
            if (xhci_ctl_buf[b] != k->last_gr_raw[b]) {
                changed = 1;
            }
        }
        if (changed) {
            for (b = 0U; b < len; b++) {
                k->last_gr_raw[b] = xhci_ctl_buf[b];
                k->report[b] = xhci_ctl_buf[b];
            }
            if (xhci_evt_log_budget > 0) {
                uint64_t r64 = (uint64_t)k->report[0] |
                               ((uint64_t)k->report[1] << 8) |
                               ((uint64_t)k->report[2] << 16) |
                               ((uint64_t)k->report[3] << 24) |
                               ((uint64_t)k->report[4] << 32) |
                               ((uint64_t)k->report[5] << 40) |
                               ((uint64_t)k->report[6] << 48) |
                               ((uint64_t)k->report[7] << 56);
                xhci_evt_log_budget--;
                kputs("xhci: gr raw=");
                kput_hex(r64);
                kputs(" b8=");
                kput_hex(k->report[8]);
                kputc('\n');
            }
            hid_process_report(k);
        }
    }
}

int xhci_cdc_present(void)
{
    return xhci_ready && xhci_cdc.active;
}

void xhci_cdc_flush(void)
{
    struct xhci_cdc_dev *c = &xhci_cdc;
    uint32_t len, idx;
    struct xhci_trb *t;
    uint64_t deadline;

    if (!xhci_ready || !c->active || cdc_tx_len == 0U || cdc_tx_busy) {
        return;
    }
    cdc_tx_busy = 1;
    len = cdc_tx_len;
    cdc_tx_len = 0U;

    dma_clean(c->tx_buf, len);
    idx = c->tx_idx;
    t = &c->tx_ring[idx];
    t->param = (uint64_t)(uintptr_t)c->tx_buf;
    t->status = len;
    t->ctrl = TRB_CTRL_TYPE(TRB_TYPE_NORMAL) | TRB_CTRL_IOC | c->tx_cycle;
    dma_clean(t, sizeof(*t));

    idx++;
    if (idx >= XHCI_BULK_RING_LEN - 1U) {
        struct xhci_trb *link = &c->tx_ring[XHCI_BULK_RING_LEN - 1U];
        link->param = (uint64_t)(uintptr_t)c->tx_ring;
        link->status = 0U;
        link->ctrl = TRB_CTRL_TYPE(TRB_TYPE_LINK) | TRB_CTRL_TC | c->tx_cycle;
        dma_clean(link, sizeof(*link));
        idx = 0U;
        c->tx_cycle ^= 1U;
    }
    c->tx_idx = idx;
    xhci_ring_doorbell(c->slot_id, c->dci_out);

    deadline = timer_now() + (timer_freq() / 20ULL); /* 50 ms タイムアウト (自前判断) */
    while (timer_now() < deadline) {
        struct xhci_trb ev;
        if (!xhci_evt_pop(&ev)) {
            continue;
        }
        uint32_t etype = (ev.ctrl >> 10) & 0x3FU;
        uint32_t eslot = (ev.ctrl >> 24) & 0xFFU;
        uint32_t eep = (ev.ctrl >> 16) & 0x1FU;
        if (etype == TRB_TYPE_XFER_EVT && eslot == c->slot_id && eep == c->dci_out) {
            break;
        }
        xhci_dispatch_event(&ev);
    }
    cdc_tx_busy = 0;
}

void xhci_cdc_putc(char ch)
{
    uint32_t max_chunk;
    if (!xhci_ready || !xhci_cdc.active || cdc_tx_busy) {
        return;
    }
    max_chunk = xhci_cdc.mps_out;
    if (max_chunk == 0U || max_chunk > 64U) {
        max_chunk = 64U;
    }
    xhci_cdc.tx_buf[cdc_tx_len++] = (uint8_t)ch;
    if (ch == '\n' || cdc_tx_len >= max_chunk) {
        xhci_cdc_flush();
    }
}

int xhci_cdc_try_getc(void)
{
    uint8_t b;
    if (!xhci_ready || !xhci_cdc.active) {
        return -1;
    }
    if (cdc_tx_len > 0U) {
        xhci_cdc_flush();
    }
    xhci_poll_events();
    if (cdc_rx_tail == cdc_rx_head) {
        return -1;
    }
    b = cdc_rx_chars[cdc_rx_tail];
    cdc_rx_tail = (cdc_rx_tail + 1U) % CDC_RX_RING_SIZE;
    return (int)b;
}

int xhci_kbd_try_getc(void)
{
    uint8_t b;
    xhci_poll_events();
    xhci_poll_get_report();
    if (kbd_char_tail == kbd_char_head) {
        return -1;
    }
    b = kbd_chars[kbd_char_tail];
    kbd_char_tail = (kbd_char_tail + 1U) % KBD_CHAR_RING_SIZE;
    return (int)b;
}

/* ---- 対話モニタ向け xHCI / USB ライブ調査 (Intel xHCI 1.2 §5, §6, §7) ---- */

void xhci_diag_full(void)
{
    uint32_t hcs1, hcs2, hcs3, hcc1, hcc2, xecp;
    uint32_t cmd, sts, mf0, mf1, p, s;

    if (!xhci_ready) {
        kputs("xhci: not ready\n");
        return;
    }
    hcs1 = mmio_r32(xhci_cap_base + 0x04ULL);
    hcs2 = mmio_r32(xhci_cap_base + 0x08ULL);
    hcs3 = mmio_r32(xhci_cap_base + 0x0CULL);
    hcc1 = mmio_r32(xhci_cap_base + 0x10ULL);
    hcc2 = mmio_r32(xhci_cap_base + 0x1CULL);
    cmd  = mmio_r32(xhci_op_base + XHCI_OP_USBCMD);
    sts  = mmio_r32(xhci_op_base + XHCI_OP_USBSTS);

    kputs("xhci: base="); kput_hex(xhci_cap_base);
    kputs(" op="); kput_hex(xhci_op_base);
    kputs(" rt="); kput_hex(xhci_rt_base);
    kputs(" db="); kput_hex(xhci_db_base);
    kputc('\n');
    kputs("  HCS1="); kput_hex(hcs1);
    kputs(" HCS2="); kput_hex(hcs2);
    kputs(" HCS3="); kput_hex(hcs3);
    kputc('\n');
    kputs("  HCC1="); kput_hex(hcc1);
    kputs(" HCC2="); kput_hex(hcc2);
    kputs(" CMD="); kput_hex(cmd);
    kputs(" STS="); kput_hex(sts);
    kputc('\n');

    /* MFINDEX (Runtime +0x00, Intel xHCI 1.2 §5.5.1): 100ms で 800 進めば正常 */
    mf0 = mmio_r32(xhci_rt_base + 0x00ULL) & 0x3FFFU;
    delay_ms(100U);
    mf1 = mmio_r32(xhci_rt_base + 0x00ULL) & 0x3FFFU;
    kputs("  MFINDEX: "); kput_dec(mf0);
    kputs(" -> "); kput_dec(mf1);
    kputs(" (delta="); kput_dec((mf1 - mf0) & 0x3FFFU);
    kputs(" / 100ms, evt_deq="); kput_dec(evt_deq);
    kputs(" cyc="); kput_dec(evt_cycle);
    kputs(")\n");

    /* Extended Capabilities walk (xHCI §7) */
    xecp = (hcc1 >> 16) & 0xFFFFU;
    if (xecp != 0U) {
        uint64_t off = (uint64_t)xecp * 4ULL;
        int guard = 0;
        kputs("  xECP:");
        while (off != 0ULL && guard++ < 16) {
            uint32_t v = mmio_r32(xhci_cap_base + off);
            uint32_t id = v & 0xFFU;
            uint32_t nxt = (v >> 8) & 0xFFU;
            kputs(" id="); kput_dec(id);
            kputs("@"); kput_hex(off);
            if (id == 2U) { /* Supported Protocol (§7.2) */
                uint32_t w2 = mmio_r32(xhci_cap_base + off + 8ULL);
                kputs("(rev="); kput_hex((v >> 16) & 0xFFFFU);
                kputs(" p="); kput_dec(w2 & 0xFFU);
                kputs("+"); kput_dec((w2 >> 8) & 0xFFU);
                kputs(")");
            }
            if (nxt == 0U) {
                break;
            }
            off += (uint64_t)nxt * 4ULL;
        }
        kputc('\n');
    }

    for (p = 1U; p <= xhci_max_ports; p++) {
        uint32_t psc = mmio_r32(xhci_op_base + XHCI_OP_PORTSC_BASE +
                                (uint64_t)(p - 1U) * 0x10ULL);
        kputs("  port "); kput_dec(p);
        kputs(" psc="); kput_hex(psc);
        kputc('\n');
    }

    for (s = 1U; s <= xhci_max_slots; s++) {
        uint32_t *sc;
        uint32_t sstate, ce, dci;
        if (xhci_dcbaa[s] == 0ULL) {
            continue;
        }
        dma_inv(xhci_dev_ctx[s], sizeof(xhci_dev_ctx[s]));
        sc = dctx_at(s, 0U);
        sstate = (sc[3] >> 27) & 0x1FU;
        ce = (sc[0] >> 27) & 0x1FU;
        kputs("  slot "); kput_dec(s);
        kputs(": state="); kput_dec(sstate);
        kputs(" addr="); kput_dec(sc[3] & 0xFFU);
        kputs(" spd="); kput_dec((sc[0] >> 20) & 0xFU);
        kputs(" route="); kput_hex(sc[0] & 0xFFFFFU);
        kputs(" hub="); kput_dec((sc[0] >> 26) & 1U);
        kputs(" tt="); kput_dec(sc[2] & 0xFFU);
        kputc('.'); kput_dec((sc[2] >> 8) & 0xFFU);
        kputc('\n');
        for (dci = 1U; dci <= ce && dci < 32U; dci++) {
            uint32_t *epc = dctx_at(s, dci);
            uint32_t epst = epc[0] & 7U;
            if (epst == 0U) {
                continue;
            }
            kputs("    ep dci="); kput_dec(dci);
            kputs(" st="); kput_dec(epst);
            kputs(" type="); kput_dec((epc[1] >> 3) & 7U);
            kputs(" mps="); kput_dec((epc[1] >> 16) & 0xFFFFU);
            kputs(" ival="); kput_dec((epc[0] >> 16) & 0xFFU);
            kputs(" trdp="); kput_hex((uint64_t)epc[2] | ((uint64_t)epc[3] << 32));
            kputc('\n');
        }
    }
}

void xhci_diag_usb(void)
{
    uint32_t h, p;
    if (!xhci_ready) {
        kputs("usb: xhci not ready\n");
        return;
    }
    kputs("usb: kbd_present="); kput_dec((uint64_t)xhci_kbd_present());
    kputs(" cdc_present="); kput_dec((uint64_t)xhci_cdc_present());
    if (xhci_cdc.active) {
        kputs(" (cdc slot="); kput_dec(xhci_cdc.slot_id);
        kputs(" in="); kput_dec(xhci_cdc.dci_in);
        kputs(" out="); kput_dec(xhci_cdc.dci_out);
        kputs(")");
    }
    kputc('\n');
    for (h = 0U; h < xhci_hub_info_count; h++) {
        uint32_t hs = xhci_hubs[h].slot_id;
        kputs("usb: hub slot="); kput_dec(hs);
        kputs(" tier="); kput_dec(xhci_hubs[h].tier);
        kputs(" nports="); kput_dec(xhci_hubs[h].nports);
        kputc('\n');
        for (p = 1U; p <= xhci_hubs[h].nports; p++) {
            int rc = xhci_ctrl_xfer(hs, 0xA3U, 0x00U, 0U, (uint16_t)p, 4U, xhci_ctl_buf);
            kputs("  p="); kput_dec(p);
            if (rc == 0) {
                uint16_t st = (uint16_t)xhci_ctl_buf[0] | ((uint16_t)xhci_ctl_buf[1] << 8);
                uint16_t ch = (uint16_t)xhci_ctl_buf[2] | ((uint16_t)xhci_ctl_buf[3] << 8);
                kputs(" st="); kput_hex(st);
                kputs(" chg="); kput_hex(ch);
            } else {
                kputs(" err="); kput_dec((uint64_t)(-rc));
            }
            kputc('\n');
        }
    }
}

void xhci_diag_kbd(int set_proto1)
{
    int i;
    if (!xhci_ready || !xhci_kbd_present()) {
        kputs("kbd: no USB HID keyboard active\n");
        return;
    }
    for (i = 0; i < XHCI_MAX_KBDS; i++) {
        struct xhci_kbd_dev *k = &xhci_kbds[i];
        uint32_t *epc;
        uint64_t end_t;
        int rc;
        if (!k->active) {
            continue;
        }
        if (set_proto1) {
            rc = xhci_ctrl_xfer(k->slot_id, 0x21U, 0x0BU, 1U, k->iface, 0U, 0);
            kputs("kbd: SET_PROTOCOL(Report=1) rc=");
            kput_dec((uint64_t)(rc < 0 ? -rc : rc));
            kputc('\n');
        }
        dma_inv(xhci_dev_ctx[k->slot_id], sizeof(xhci_dev_ctx[k->slot_id]));
        epc = dctx_at(k->slot_id, k->dci);
        kputs("kbd: slot="); kput_dec(k->slot_id);
        kputs(" dci="); kput_dec(k->dci);
        kputs(" epc0..4=");
        kput_hex(epc[0]); kputc(' ');
        kput_hex(epc[1]); kputc(' ');
        kput_hex(epc[2]); kputc(' ');
        kput_hex(epc[3]); kputc(' ');
        kput_hex(epc[4]); kputc('\n');
        kputs("kbd: ring[0] param="); kput_hex(k->ring[0].param);
        kputs(" st="); kput_hex(k->ring[0].status);
        kputs(" ctrl="); kput_hex(k->ring[0].ctrl);
        kputc('\n');

        /* HID Report Descriptor 先頭 16B (HID 1.11 §7.1.1) */
        rc = xhci_ctrl_xfer(k->slot_id, 0x81U, 0x06U, 0x2200U, k->iface, 16U, xhci_ctl_buf);
        kputs("kbd: rdesc16 rc="); kput_dec((uint64_t)(rc < 0 ? -rc : rc));
        if (rc == 0) {
            int j;
            kputs(" bytes=");
            for (j = 0; j < 16; j++) {
                static const char h[] = "0123456789abcdef";
                kputc(h[(xhci_ctl_buf[j] >> 4) & 0xF]);
                kputc(h[xhci_ctl_buf[j] & 0xF]);
                kputc(' ');
            }
        }
        kputc('\n');

        kputs("kbd: pressing keys on Hammer now (3s live watch)...\n");
        xhci_cdc_flush();
        xhci_evt_log_budget = 16;
        xhci_ring_doorbell(k->slot_id, k->dci);
        end_t = timer_now() + timer_freq() * 3ULL;
        while (timer_now() < end_t) {
            xhci_poll_events();
        }
        dma_inv(xhci_dev_ctx[k->slot_id], sizeof(xhci_dev_ctx[k->slot_id]));
        epc = dctx_at(k->slot_id, k->dci);
        kputs("kbd: after 3s epst="); kput_dec(epc[0] & 7U);
        kputs(" trdp="); kput_hex((uint64_t)epc[2] | ((uint64_t)epc[3] << 32));
        kputs(" evt_seen="); kput_dec((uint64_t)xhci_diag_got_evt);
        kputc('\n');
    }
}
