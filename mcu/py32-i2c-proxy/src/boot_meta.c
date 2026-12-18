#include <stddef.h>
#include "py32f0xx.h"
#include "boot_meta.h"
#include "flash.h"
#include "crc.h"

struct py32_meta g_meta;
uint8_t g_slot_valid[2];
uint8_t g_active;
struct py32_img_hdr g_slot_hdr[2];
uint8_t g_reset_cause;
volatile struct py32_bootram *const g_br = (volatile struct py32_bootram *)PY32_BOOTRAM_ADDR;

static uint32_t meta_cur;                /* page holding the record in g_meta */

static void rd(void *dst, uint32_t addr, uint32_t len)
{
    uint8_t *d = dst;
    for (uint32_t i = 0; i < len; i++)
        d[i] = *(volatile uint8_t *)(addr + i);
}

static int meta_valid(const struct py32_meta *m)
{
    return m->magic == PY32_META_MAGIC && m->layout == PY32_META_LAYOUT &&
           m->active <= 1u && m->state <= PY32_STATE_TRIAL &&
           m->request <= PY32_REQ_ROLLBACK && m->prev <= 1u &&
           crc16(m, offsetof(struct py32_meta, crc)) == m->crc;
}

void meta_load(void)
{
    struct py32_meta a, b;
    rd(&a, PY32_META0_ADDR, sizeof a);
    rd(&b, PY32_META1_ADDR, sizeof b);
    int va = meta_valid(&a), vb = meta_valid(&b);

    if (va && (!vb || (int16_t)(a.seq - b.seq) >= 0)) {
        g_meta = a;
        meta_cur = PY32_META0_ADDR;
    } else if (vb) {
        g_meta = b;
        meta_cur = PY32_META1_ADDR;
    } else {
        /* blank or both damaged: a fresh module starts on slot A, confirmed */
        __builtin_memset(&g_meta, 0, sizeof g_meta);
        g_meta.magic = PY32_META_MAGIC;
        g_meta.layout = PY32_META_LAYOUT;
        g_meta.state = PY32_STATE_NORMAL;
        g_meta.prev = 1;
        meta_cur = PY32_META1_ADDR;      /* the first write lands on page 0 */
    }
}

int meta_store(struct py32_meta *m)
{
    uint8_t page[PY32_PAGE_SIZE] __attribute__((aligned(4)));
    uint32_t target = (meta_cur == PY32_META0_ADDR) ? PY32_META1_ADDR : PY32_META0_ADDR;

    m->magic = PY32_META_MAGIC;
    m->layout = PY32_META_LAYOUT;
    m->seq = (uint16_t)(g_meta.seq + 1u);
    m->crc = crc16(m, offsetof(struct py32_meta, crc));

    __builtin_memset(page, 0xFF, sizeof page);
    __builtin_memcpy(page, m, sizeof *m);
    if (flash_page_erase(target))
        return -1;
    if (flash_page_program(target, page))
        return -1;
    g_meta = *m;
    meta_cur = target;
    return 0;
}

int image_check(uint32_t base)
{
    struct py32_img_hdr h;
    uint32_t sp, pc;

    rd(&h, base, sizeof h);
    if (h.magic != PY32_IMG_MAGIC || h.layout != PY32_IMG_LAYOUT)
        return -1;
    if (h.link_base != base + PY32_HDR_SIZE)
        return -1;                      /* linked for the other slot */
    if (h.length < 8u || h.length > PY32_SLOT_SIZE - PY32_HDR_SIZE)
        return -1;
    if (h.hdr_crc != crc32(&h, offsetof(struct py32_img_hdr, hdr_crc), 0u))
        return -1;
    sp = *(volatile uint32_t *)(base + PY32_HDR_SIZE);
    pc = *(volatile uint32_t *)(base + PY32_HDR_SIZE + 4u);
    if ((sp & 0xFFFE0000u) != 0x20000000u || sp < 0x20000100u || sp > 0x20002000u)
        return -1;
    if (!(pc & 1u) || (pc - 1u) < base || (pc - 1u) >= base + PY32_SLOT_SIZE)
        return -1;
    if (h.crc32 != crc32((const void *)(base + PY32_HDR_SIZE), h.length, 0u))
        return -1;
    g_slot_hdr[base == PY32_SLOT_A_BASE ? 0 : 1] = h;
    return 0;
}

/* registers both images answer identically */
int sys_reg_read8(uint8_t r, int in_boot, uint8_t *v)
{
    switch (r) {
    case PY32_REG_ID:
        *v = 0x11;
        return 1;
    case PY32_REG_VERSION:
        *v = in_boot ? PY32_BOOT_VERSION : (uint8_t)PY32_FW_VERSION;
        return 1;
    case PY32_REG_BUILD_ID:
    case PY32_REG_BUILD_ID + 1u:
    case PY32_REG_BUILD_ID + 2u:
    case PY32_REG_BUILD_ID + 3u:
        *v = (uint8_t)(PY32_BUILD_ID >> (8u * (r - PY32_REG_BUILD_ID)));
        return 1;
    case PY32_REG_FW_STATE:
        *v = (uint8_t)((g_slot_valid[0] ? 1u : 0u) | (g_slot_valid[1] ? 2u : 0u) |
                       ((uint32_t)g_active << 2) | ((uint32_t)(in_boot != 0) << 3) |
                       ((g_meta.state == PY32_STATE_TRIAL) ? 16u : 0u));
        return 1;
    case PY32_REG_BOOT_PROTO:
        *v = PY32_BOOT_PROTO;
        return 1;
    case PY32_REG_STRIKES:
        *v = g_meta.strikes;
        return 1;
    case PY32_REG_RESET_CAUSE:
        *v = g_reset_cause;
        return 1;
    default:
        return 0;
    }
}
