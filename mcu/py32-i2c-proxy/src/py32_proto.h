/*
 * py32_proto.h — single source of truth for the PY32 bridge: flash layout,
 * image format and register map. Included by the bootloader and the
 * application; the kernel driver keeps a hand-synced copy of the register
 * defines (bsp/drivers/misc/py32-i2c-bridge/py32-i2c-bridge.h) and
 * tools/mkimage.py + tools/bench/py32-ota-check.py parse the PY32_* defines
 * from this file. Change it here first.
 */
#ifndef PY32_PROTO_H
#define PY32_PROTO_H

#include <stdint.h>

/* ---- flash layout: 64 KB, 4 KB erase sectors, 128 B program pages -------- */
#define PY32_FLASH_BASE     0x08000000u
#define PY32_BOOT_BASE      0x08000000u     /* sectors 0-1, never updated in the field */
#define PY32_BOOT_SIZE      0x2000u
#define PY32_SLOT_A_BASE    0x08002000u     /* sectors 2-7 */
#define PY32_SLOT_B_BASE    0x08008000u     /* sectors 8-13 */
#define PY32_SLOT_SIZE      0x6000u
#define PY32_META0_ADDR     0x0800F000u     /* two 128 B pages, used alternately */
#define PY32_META1_ADDR     0x0800F080u
#define PY32_PAGE_SIZE      128u
#define PY32_SECTOR_SIZE    4096u
#define PY32_BOOTRAM_ADDR   0x20001FE0u     /* 32 B at the top of RAM, kept across resets */

/* 24 MHz: a page program stalls the whole core ~1.1 ms, any erase ~3.9 ms */
#define PY32_T_FLASH_MS     4u              /* host waits at least this after a FLASH command */
#define PY32_T_ERASE_MS     10u             /* host polls at most this often while erasing */
#define PY32_T_STOP_US      100u            /* host silence between its own transactions: the
                                             * comparator reset at STOP blinds the slave for
                                             * 15-20 us (2026-12-09: 1.7 % of the STARTs in a
                                             * 1 ms window were lost) */
#ifndef PY32_REARM_IDLE_MS
#define PY32_REARM_IDLE_MS  2u              /* comparator re-arm after this much idle (ms ticks) */
#endif

/* ---- versions ----------------------------------------------------------- */
#ifndef PY32_FW_VERSION
#define PY32_FW_VERSION     0x53u           /* register 0x01, application */
#endif
#ifndef PY32_BUILD_ID
#define PY32_BUILD_ID       0u
#endif
#define PY32_BOOT_VERSION   0x10u           /* register 0x01 while in the bootloader */
#define PY32_BOOT_PROTO     0x10u           /* register 0x07 */

/* ---- register map ------------------------------------------------------- */
/* system block: answered by both images; 0x00 / 0x01 / 0x38-0x43 / 0xF0-0xF9
 * / 0xFE are the fw 0.4C map and are unchanged */
#define PY32_REG_ID         0x00u /* r  own address (0x11) */
#define PY32_REG_VERSION    0x01u /* r  application version, 0x10 in the bootloader */
#define PY32_REG_BUILD_ID   0x02u /* r  4 bytes LE */
#define PY32_REG_FW_STATE   0x06u /* r  b0 slot A valid, b1 slot B valid, b2 active = B,
                                      b3 in the bootloader, b4 trial (not confirmed) */
#define PY32_REG_BOOT_PROTO 0x07u /* r  bootloader protocol version */
#define PY32_REG_STRIKES    0x08u /* r  boots without reaching the healthy point */
#define PY32_REG_RESET_CAUSE 0x09u /* r RCC_CSR >> 24: b1 OBL b2 PIN b3 PWR b4 SFT b5 IWDG b6 WWDG */
#define PY32_REG_CMD        0x0Au /* w  0xB0 reset and stay in the bootloader, 0x01 confirm,
                                      0x5A boot the other slot at the next reset */
/* new diagnostics (application): b0 = low byte */
#define PY32_REG_REARMS     0x10u /* r  comparator re-arms */
#define PY32_REG_BERR       0x11u /* r  I2C1 bus errors */
#define PY32_REG_ARLO       0x12u /* r  I2C1 arbitration lost */
#define PY32_REG_OVR        0x13u /* r  I2C1 overrun */
#define PY32_REG_WD_BOOTS   0x14u /* r  watchdog resets since power-on */
#define PY32_REG_LAST_RUN_S 0x15u /* r  seconds the previous run lasted */

/* chip identity (application, fw 0x53 on): the factory 96-bit unique ID as
 * it sits at UID_BASE (0x1FFF0E00, three little-endian words). A plain read,
 * no command; reads 0xFF on older firmware and in the bootloader */
#define PY32_REG_UID        0x20u /* r  12 bytes: the chip's unique ID */

/* upgrade block: bootloader only; the application ignores it (reads 0xFF) */
#define PY32_REG_OTA_STATE  0x50u /* r  0 idle 1 erasing 2 ready 3 verifying 4 done 5 error */
#define PY32_REG_OTA_ERROR  0x51u /* r  see PY32_OTA_ERR_* */
#define PY32_REG_OTA_OFFSET 0x52u /* r  4 bytes LE: next write offset in the slot */
#define PY32_REG_OTA_SIZE   0x56u /* w  4 bytes LE: image length (header included) */
#define PY32_REG_OTA_CMD    0x5Au /* w  1 begin 2 finalize 3 abort 4 activate 5 flash */
#define PY32_REG_OTA_DATA   0x5Bu /* w  burst: fills the page buffer, pointer parks */
#define PY32_REG_OTA_CRC    0x5Cu /* w  4 bytes LE: CRC32 the host computed (checked at finalize) */
#define PY32_REG_OTA_BUFLEN 0x60u /* r  bytes in the page buffer */
#define PY32_REG_OTA_TFLASH 0x62u /* r  PY32_T_FLASH_MS */
#define PY32_REG_OTA_TERASE 0x63u /* r  PY32_T_ERASE_MS */

#define PY32_OTA_IDLE       0u
#define PY32_OTA_ERASING    1u
#define PY32_OTA_READY      2u
#define PY32_OTA_VERIFYING  3u
#define PY32_OTA_DONE       4u
#define PY32_OTA_ERROR      5u

#define PY32_OTA_ERR_NONE       0u
#define PY32_OTA_ERR_STATE      1u   /* command not valid in this state */
#define PY32_OTA_ERR_SIZE       2u   /* length 0 or larger than a slot */
#define PY32_OTA_ERR_FLASH      3u   /* erase / program / read-back failed */
#define PY32_OTA_ERR_INCOMPLETE 4u   /* finalize before every page arrived */
#define PY32_OTA_ERR_HEADER     5u   /* bad image header */
#define PY32_OTA_ERR_WRONG_SLOT 6u   /* image linked for the other slot */
#define PY32_OTA_ERR_CRC        7u   /* payload CRC mismatch */

#define PY32_OTA_CMD_BEGIN     1u
#define PY32_OTA_CMD_FINALIZE  2u
#define PY32_OTA_CMD_ABORT     3u
#define PY32_OTA_CMD_ACTIVATE  4u
#define PY32_OTA_CMD_FLASH     5u

#define PY32_CMD_STAY_BOOT     0xB0u
#define PY32_CMD_CONFIRM       0x01u
#define PY32_CMD_ROLLBACK      0x5Au

/* ---- image --------------------------------------------------------------
 * A slot image = header page + the application linked at slot base +
 * PY32_HDR_SIZE (vector table first). The header page is 256 bytes because
 * Cortex-M0+ VTOR ignores the low 8 address bits: a vector table at slot
 * base + 0x20 was really read from slot base (bench 2026-12-09: SysTick
 * vector = 0 -> jump to 0 -> lockup). Validity = header magic + header CRC
 * + payload CRC. */
#define PY32_IMG_MAGIC      0x50593349u     /* "I3YP" in memory */
#define PY32_IMG_LAYOUT     1u
#define PY32_HDR_SIZE       256u

struct __attribute__((packed)) py32_img_hdr {
    uint32_t magic;
    uint16_t layout;
    uint8_t  version;
    uint8_t  reserved;
    uint32_t build_id;
    uint32_t link_base;       /* slot base + PY32_HDR_SIZE: 256 B aligned */
    uint32_t length;          /* payload bytes after this header */
    uint32_t crc32;           /* over the payload */
    uint32_t hdr_crc;         /* over the first 24 bytes */
};

/* The file shipped to the host: container + slot A image + slot B image */
#define PY32_CT_MAGIC       0x50593344u
#define PY32_CT_HDR_SIZE    28u
struct __attribute__((packed)) py32_container_hdr {
    uint32_t magic;
    uint8_t  version;
    uint8_t  layout;
    uint16_t reserved;
    uint32_t build_id;
    uint32_t a_off, a_len;
    uint32_t b_off, b_len;
};

/* ---- metadata: one record per 128 B page, the newer valid one wins ------- */
#define PY32_META_MAGIC     0x5250u
#define PY32_META_LAYOUT    1u
#define PY32_STATE_NORMAL   0u
#define PY32_STATE_TRIAL    1u
#define PY32_REQ_NONE       0u
#define PY32_REQ_STAY       1u
#define PY32_REQ_ROLLBACK   2u
#define PY32_STRIKE_LIMIT   3u
#define PY32_CONFIRM_S      10u   /* the application confirms itself after this */
#define PY32_HANG_WINDOW_S  60u   /* watchdog resets inside this window count as hangs */
#define PY32_BOOT_IDLE_MS   30000u

struct __attribute__((packed)) py32_meta {
    uint16_t magic;
    uint8_t  layout;
    uint8_t  active;        /* 0 = slot A, 1 = slot B */
    uint16_t seq;
    uint8_t  state;
    uint8_t  strikes;
    uint8_t  request;
    uint8_t  prev;          /* slot to fall back to while on trial */
    uint16_t crc;           /* CRC-16/CCITT-FALSE over the first 10 bytes */
};

/* ---- RAM handed from the bootloader to the application (kept across a
 * reset, lost at power-off; everything here is advisory) ------------------- */
#define PY32_BOOTRAM_MAGIC  0xB007A55Au
struct __attribute__((packed)) py32_bootram {
    uint32_t magic;
    uint32_t run_s;         /* seconds of the current run, counted by the application */
    uint8_t  fault;         /* HardFault happened in this run */
    uint8_t  app_started;   /* the application of this run got as far as main() */
    uint8_t  hang_runs;     /* consecutive watchdog resets inside the hang window */
    uint8_t  last_run_s;    /* how long the previous run lasted (saturated 255) */
    uint16_t wd_boots;      /* watchdog resets since power-on */
    uint8_t  slot_valid[2];
    uint8_t  active;
    uint8_t  state;
    uint8_t  strikes;
    uint8_t  pad[18];
};

#endif /* PY32_PROTO_H */
