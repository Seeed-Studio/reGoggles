/*
 * bootloader — reGoggles MODULE2 SAMD21 IO-expander, boot stage.
 *
 * Runs from 0x0000 (24 KB) on every reset, before the application:
 *
 *   1. read the boot metadata and apply the A/B decision (rollback when the
 *      bootcount is exhausted),
 *   2. jump into a valid slot,
 *   3. otherwise STAY HERE and serve the OTA register block at the fixed
 *      factory address (0x21) so the module is always recoverable over I2C.
 *
 * OTA write path: the host streams one 256-byte page at a time to
 * RG_REG_OTA_DATA and waits for RG_REG_OTA_OFFSET to advance. Flash work
 * happens in the main loop, never in the Wire interrupt — a row erase stalls
 * the CPU for milliseconds and would break the transaction in progress.
 *
 * BOOTPROT is deliberately left unprogrammed in EVT builds: this image stays
 * rewritable, so a bad bootloader can be replaced over SWD. The fuse is set
 * at production time only (SPEC §6.4).
 */
#include <Arduino.h>
#include <Wire.h>
#include <FlashStorage.h>

#include <samd21_proto.h>
#include <nvstore.h>

/* Bench builds set this to 1 so slots flashed over SWD (which carry no
 * metadata registration) still boot. Production keeps 0: an unregistered
 * slot is never executed, which is what makes the no-SWD field model
 * airtight -- see slot_bootable() and SPEC §6.4. */
#ifndef RG_BENCH_ADOPTION
#define RG_BENCH_ADOPTION 0
#endif

/* One FlashClass per slot: the address is captured at construction, so a
 * single instance cannot serve both. */
static FlashClass s_flash_a((const void *)RG_SLOT_A_BASE, RG_SLOT_SIZE);
static FlashClass s_flash_b((const void *)RG_SLOT_B_BASE, RG_SLOT_SIZE);

static rg_meta s_meta;

/* Self-test trial: after ACTIVATE the bootloader owns this counter
 * (rg_meta.reserved) because the application's boot confirmation clears
 * UPGRADE/boot_count. A working app proves handover by setting STAY_BOOT;
 * a broken one cannot, its trial expires, and the bootloader rolls back to
 * the other slot. This is independent of the application's confirm path. */
#define RG_META_RESERVED_TRIAL 1u   /* non-zero byte value when armed */
#define RG_SELFTEST_TIMEOUT_MS 5000u

/* ── OTA session state ───────────────────────────────────────────────── */
static bool     s_session;
static uint8_t  s_target;
static uint32_t s_offset;        /* bytes flushed to flash                */
static uint32_t s_image_len;     /* exact image length from the host      */
static uint32_t s_crc_run;       /* CRC32 over received bytes             */
static uint32_t s_crc_expect;
static uint8_t  s_page[RG_NV_PAGE_SIZE];
static volatile uint16_t s_page_len;
static volatile bool     s_flush_pending;
static uint8_t  s_state = RG_OTA_STATE_IDLE;
static uint8_t  s_error = RG_OTA_ERR_NONE;

static FlashClass &slot_flash(uint8_t slot)
{
	return slot == RG_SLOT_B ? s_flash_b : s_flash_a;
}

/* ── boot decision ───────────────────────────────────────────────────── */

static bool slot_programmed(uint8_t slot)
{
	return s_meta.slot_len[slot] != 0 && s_meta.slot_crc32[slot] != 0;
}

/* Bench adoption: a slot flashed over SWD carries no metadata entry (only
 * OTA FINALIZE writes slot_len/slot_crc32), yet it must still run. Accept it
 * when the image looks like a bootable ARM vector table: initial SP inside
 * SRAM and reset vector inside the slot. An OTA-installed slot always has
 * metadata, so this cannot mask a corrupt OTA image. */
static bool slot_looks_bootable(uint8_t slot)
{
	uint32_t base = rg_slot_base(slot);
	uint32_t sp = *(volatile uint32_t *)(base + 0);
	uint32_t pc = *(volatile uint32_t *)(base + 4);

	return (sp & 0xFFFE0000u) == 0x20000000u &&
	       pc >= base && pc < base + RG_SLOT_SIZE;
}

/* Verify a registered slot's content against the CRC32 recorded at
 * FINALIZE. Registration alone only proves the content matched at install
 * time; post-registration flash wear would otherwise crash-loop the module
 * with no I2C surface left -- the one dead-end state observed on EVT2
 * (corrupted code with a sane-looking vector table), which the OTA channel
 * itself cannot reach but the field can. ~18 kB of CRC32 costs well under
 * 1 ms at 48 MHz. */
static bool slot_crc_ok(uint8_t slot)
{
	uint32_t len = s_meta.slot_len[slot];
	uint32_t crc;

	if (len == 0 || len > RG_SLOT_SIZE)
		return false;
	crc = rg_crc32_update(0xFFFFFFFFu, (const void *)rg_slot_base(slot),
			      len);
	return rg_crc32_final(crc) == s_meta.slot_crc32[slot];
}

#if RG_BENCH_ADOPTION
/* Bench adoption: a slot flashed over SWD carries no metadata entry (only
 * OTA FINALIZE writes slot_len/slot_crc32), yet it must still run. Accept it
 * when the image looks like a bootable ARM vector table (slot_looks_bootable
 * above). An OTA-installed slot always has metadata, so the heuristic never
 * masks a corrupt OTA image.
 * PRODUCTION builds (env:boot_prod) compile this OFF: every field state
 * then converges to "run a CRC-verified slot / roll back / serve OTA" --
 * the bootloader never executes unverified code, so no damage shape can
 * strand the module off the I2C recovery surface. */
static bool slot_bootable(uint8_t slot)
{
	if (slot_programmed(slot))
		return slot_crc_ok(slot);
	return slot_looks_bootable(slot);
}
#else
static bool slot_bootable(uint8_t slot)
{
	return slot_programmed(slot) && slot_crc_ok(slot);
}
#endif

/* Count a boot attempt and roll back when the limit is exhausted. Only runs
 * while an upgrade is pending, so a normal boot never writes flash. */
static void account_boot(void)
{
	/* Self-test trial first: it is bootloader-owned state (reserved) and
	 * must survive the application's boot confirmation. The app's confirm
	 * clears UPGRADE/boot_count, so the classic bootcount cannot catch a
	 * "runs but cannot hand over" image; this counter can. */
	if (s_meta.reserved) {
		if (s_meta.reserved >= s_meta.bootlimit) {
			s_meta.active_slot = (s_meta.active_slot == RG_SLOT_A)
						 ? RG_SLOT_B : RG_SLOT_A;
			s_meta.reserved = 0;
			s_meta.flags &= (uint8_t)~RG_META_FLAG_UPGRADE;
			s_meta.boot_count = 0;
		} else {
			s_meta.reserved++;
		}
		nv::write_meta(&s_meta);
		return;
	}

	if (!(s_meta.flags & RG_META_FLAG_UPGRADE))
		return;

	s_meta.boot_count++;
	if (s_meta.boot_count > s_meta.bootlimit) {
		s_meta.active_slot = (s_meta.active_slot == RG_SLOT_A) ? RG_SLOT_B
								      : RG_SLOT_A;
		s_meta.flags &= (uint8_t)~RG_META_FLAG_UPGRADE;
		s_meta.boot_count = 0;
	}
	nv::write_meta(&s_meta);
}

static void jump_to_app(uint32_t base)
{
	uint32_t sp = *(volatile uint32_t *)(base + 0);
	uint32_t pc = *(volatile uint32_t *)(base + 4);

	if ((sp & 0xFFFE0000u) != 0x20000000u || pc < base ||
	    pc >= base + RG_SLOT_SIZE)
		return;

	__disable_irq();
	SCB->VTOR = base;
	__DSB();
	__ISB();
	__set_MSP(sp);
	/* The application runs its own startup and expects a live interrupt
	 * state; leaving PRIMASK set would kill Wire and millis(). */
	__enable_irq();
	((void (*)(void))pc)();
}

/* ── deferred flash work (main loop only) ────────────────────────────── */

static void flush_page(void)
{
	FlashClass &fc = slot_flash(s_target);
	uint32_t addr = rg_slot_base(s_target) + s_offset;

	/* Pad the tail so the final chunk is a full write. */
	for (uint16_t i = s_page_len; i < RG_NV_PAGE_SIZE; i++)
		s_page[i] = 0xFF;

	/* SAMD21 geometry (verified against NVMCTRL and the uf2 bootloader):
	 * page = 64 B, row = 4 pages = 256 B, and a row is the erase unit.
	 * Our chunk is one row, so every flush erases exactly one row. */
	noInterrupts();
	NVMCTRL->STATUS.reg = NVMCTRL_STATUS_MASK;   /* clear stale errors */
	fc.erase((const void *)addr, 1);
	/* "no other flash writes while the page buffer is being filled"
	 * (uf2-samdx1 flash_samd21.c): they cause lock-ups. */
	fc.write((const void *)addr, s_page, RG_NV_PAGE_SIZE);
	NVMCTRL->STATUS.reg = NVMCTRL_STATUS_MASK;
	interrupts();

	s_offset += RG_NV_PAGE_SIZE;
	s_page_len = 0;
}

static void ota_finish(void)
{
	s_state = RG_OTA_STATE_VERIFYING;

	if (s_page_len)
		flush_page();

	uint32_t crc = rg_crc32_final(s_crc_run);
	if (crc != s_crc_expect) {
		s_error = RG_OTA_ERR_CRC;
		s_state = RG_OTA_STATE_ERROR;
		s_session = false;
		return;
	}

	/* Register the slot so the next boot verifies-and-jumps without the
	 * SWD-adoption heuristic. */
	s_meta.slot_len[s_target] = s_image_len;
	s_meta.slot_crc32[s_target] = crc;
	nv::write_meta(&s_meta);

	s_state = RG_OTA_STATE_DONE;
	s_session = false;
}

static void ota_service(void)
{
	if (s_flush_pending) {
		s_flush_pending = false;
		flush_page();
	}
}

/* ── OTA commands ────────────────────────────────────────────────────── */

static void ota_command(uint8_t cmd)
{
	switch (cmd) {
	case RG_OTA_CMD_BEGIN:
		if (s_target > RG_SLOT_B) {
			s_error = RG_OTA_ERR_BAD_SLOT;
			s_state = RG_OTA_STATE_ERROR;
			return;
		}
		s_session = true;
		s_offset = 0;
		s_page_len = 0;
		s_flush_pending = false;
		s_crc_run = 0xFFFFFFFFu;
		/* s_crc_expect is host-supplied upload metadata: it is written
		 * before the payload and must survive BEGIN. */
		s_error = RG_OTA_ERR_NONE;
		s_state = RG_OTA_STATE_WRITING;
		break;

	case RG_OTA_CMD_FINALIZE:
		if (!s_session) {
			s_error = RG_OTA_ERR_NO_SESSION;
			s_state = RG_OTA_STATE_ERROR;
			return;
		}
		ota_finish();
		break;

	case RG_OTA_CMD_ABORT:
		s_session = false;
		s_page_len = 0;
		s_flush_pending = false;
		s_state = RG_OTA_STATE_IDLE;
		break;

	case RG_OTA_CMD_ACTIVATE:
		/* Refuse to activate a slot that never passed FINALIZE: that is
		 * the one way this design could brick the module. */
		if (!slot_programmed(s_target)) {
			s_error = RG_OTA_ERR_NO_SESSION;
			s_state = RG_OTA_STATE_ERROR;
			return;
		}
		s_meta.active_slot = s_target;
		s_meta.flags |= RG_META_FLAG_UPGRADE;
		s_meta.reserved = RG_META_RESERVED_TRIAL;
		s_meta.boot_count = 0;
		nv::write_meta(&s_meta);
		delay(30);
		NVIC_SystemReset();
		break;

	default:
		break;
	}
}

/* ── register surface while staying in the bootloader ────────────────── */

static uint8_t slot_state_bits(void)
{
	uint8_t state = 0;

	if (slot_programmed(RG_SLOT_A))
		state |= RG_SLOT_A_OK;
	if (slot_programmed(RG_SLOT_B))
		state |= RG_SLOT_B_OK;
	if (s_meta.active_slot == RG_SLOT_B)
		state |= RG_SLOT_ACTIVE_B;
	return state;
}

static uint8_t ota_read_multibyte(uint8_t reg)
{
	uint32_t v;

	if (reg >= RG_REG_OTA_OFFSET && reg < RG_REG_OTA_OFFSET + 4) {
		v = s_offset;
		reg -= RG_REG_OTA_OFFSET;
	} else if (reg >= RG_REG_OTA_SIZE && reg < RG_REG_OTA_SIZE + 4) {
		v = s_image_len;
		reg -= RG_REG_OTA_SIZE;
	} else if (reg >= RG_REG_OTA_CRC32 && reg < RG_REG_OTA_CRC32 + 4) {
		v = rg_crc32_final(s_crc_run);
		reg -= RG_REG_OTA_CRC32;
	} else if (reg >= RG_REG_OTA_CRC_EXPECT && reg < RG_REG_OTA_CRC_EXPECT + 4) {
		v = s_crc_expect;
		reg -= RG_REG_OTA_CRC_EXPECT;
	} else {
		return 0xFF;
	}
	return (uint8_t)(v >> (8 * reg));
}

static void ota_write_multibyte(uint8_t reg, uint8_t val)
{
	uint32_t *v;
	uint8_t idx;

	if (reg >= RG_REG_OTA_SIZE && reg < RG_REG_OTA_SIZE + 4) {
		v = &s_image_len;
		idx = (uint8_t)(reg - RG_REG_OTA_SIZE);
	} else if (reg >= RG_REG_OTA_CRC_EXPECT && reg < RG_REG_OTA_CRC_EXPECT + 4) {
		v = &s_crc_expect;
		idx = (uint8_t)(reg - RG_REG_OTA_CRC_EXPECT);
	} else {
		return;
	}
	*v = (*v & ~(0xFFu << (8 * idx))) | ((uint32_t)val << (8 * idx));
}

static uint8_t boot_read(uint8_t reg)
{
	switch (reg) {
	case RG_REG_ID:            return RG_I2C_ADDR_DEFAULT;
	case RG_REG_VERSION:       return RG_BOOT_PROTO_VERSION;
	case RG_REG_BUILD_ID + 0:  return (uint8_t)(RG_BUILD_ID >> 0);
	case RG_REG_BUILD_ID + 1:  return (uint8_t)(RG_BUILD_ID >> 8);
	case RG_REG_BUILD_ID + 2:  return (uint8_t)(RG_BUILD_ID >> 16);
	case RG_REG_BUILD_ID + 3:  return (uint8_t)(RG_BUILD_ID >> 24);
	case RG_REG_FW_STATE:      return slot_state_bits() | RG_FW_STATE_IN_BOOT;
	case RG_REG_BOOT_VERSION:  return RG_BOOT_PROTO_VERSION;
	case RG_REG_BOOT_COUNT:    return s_meta.boot_count;

	case RG_REG_OTA_STATE:     return s_state;
	case RG_REG_OTA_TARGET:    return s_target;
	case RG_REG_OTA_SLOT_STAT: return slot_state_bits();
	case RG_REG_OTA_ERROR:     return s_error;

	default:
		if (reg >= RG_REG_OTA_OFFSET && reg <= RG_REG_OTA_CRC_EXPECT + 3)
			return ota_read_multibyte(reg);
		return 0xFF;   /* the hardware block belongs to the application */
	}
}

static void boot_write(uint8_t reg, uint8_t val)
{
	switch (reg) {
	case RG_REG_OTA_TARGET:
		s_target = val;
		break;
	case RG_REG_OTA_CMD:
		ota_command(val);
		break;
	default:
		/* Little-endian multi-byte fields: the pointer auto-increment
		 * maps consecutive register addresses onto successive bytes. */
		ota_write_multibyte(reg, val);
		break;
	}
}

/* One streamed byte of the image: buffered only, never written here. */
static void ota_data_byte(uint8_t b)
{
	if (!s_session || s_page_len >= RG_NV_PAGE_SIZE)
		return;

	s_page[s_page_len++] = b;
	s_crc_run = rg_crc32_update(s_crc_run, &b, 1);
	if (s_page_len == RG_NV_PAGE_SIZE)
		s_flush_pending = true;
}

/* ── wire ────────────────────────────────────────────────────────────── */

static volatile uint8_t s_reg_ptr;
static volatile bool s_have_addr;
static volatile bool s_stream_data;   /* remaining bytes are OTA payload */

static void consume(void)
{
	while (Wire.available()) {
		uint8_t d = (uint8_t)Wire.read();

		if (s_stream_data) {
			ota_data_byte(d);
			continue;
		}
		if (!s_have_addr) {
			s_reg_ptr = d;
			s_have_addr = true;
			/* A write starting at OTA_DATA streams the rest of the
			 * transaction into the page buffer. */
			s_stream_data = (d == RG_REG_OTA_DATA);
			continue;
		}
		boot_write(s_reg_ptr, d);
		s_reg_ptr++;
	}
}

static void on_receive(int n)
{
	(void)n;
	consume();
	s_have_addr = false;
	s_stream_data = false;
}

static void on_request(void)
{
	consume();
	Wire.write(boot_read(s_reg_ptr));
	s_reg_ptr++;
}

static void serve_forever(bool boot_on_timeout)
{
	Wire.begin(RG_I2C_ADDR_DEFAULT);
	Wire.onReceive(on_receive);
	Wire.onRequest(on_request);

	uint32_t t0 = millis();
	for (;;) {
		ota_service();
		/* Self-test handover: a working app enters here with STAY_BOOT
		 * and no OTA session follows. After a short grace period, boot
		 * the (already active) app again. A real OTA starts BEGIN well
		 * inside this window. */
		if (boot_on_timeout && s_state == RG_OTA_STATE_IDLE &&
		    millis() - t0 >= RG_SELFTEST_TIMEOUT_MS) {
			uint8_t active = s_meta.active_slot;
			if (slot_bootable(active))
				jump_to_app(rg_slot_base(active));
			boot_on_timeout = false;
		}
	}
}

void setup(void)
{
	if (!nv::read_meta(&s_meta)) {
		rg_meta_default(&s_meta);
		nv::write_meta(&s_meta);
	}

	/* A STAY_BOOT handover is also the self-test proof: handle it BEFORE
	 * account_boot so a trial on its last allowed boot is not rolled back
	 * after the app has already demonstrated the handover. */
	rg_config cfg;
	if (nv::read_config(&cfg) && (cfg.flags & RG_CFG_FLAG_STAY_BOOT)) {
		cfg.flags &= (uint8_t)~RG_CFG_FLAG_STAY_BOOT;
		nv::write_config(&cfg);

		bool dirty = false;
		if (s_meta.reserved) {
			s_meta.reserved = 0;   /* self-test passed */
			dirty = true;
		}
		if (s_meta.flags & RG_META_FLAG_UPGRADE) {
			s_meta.flags &= (uint8_t)~RG_META_FLAG_UPGRADE;
			s_meta.boot_count = 0;
			dirty = true;
		}
		if (dirty)
			nv::write_meta(&s_meta);
		serve_forever(true);
	}

	account_boot();

	uint8_t active = s_meta.active_slot;
	if (slot_bootable(active))
		jump_to_app(rg_slot_base(active));

	/* The active slot cannot run. Fall back to the other one AND record the
	 * switch: leaving active_slot pointing at a dead image would make every
	 * boot retry it, and the fallback image would otherwise "confirm" a boot
	 * it never had (SPEC §6.2). */
	uint8_t other = (active == RG_SLOT_A) ? RG_SLOT_B : RG_SLOT_A;
	if (slot_bootable(other)) {
		s_meta.active_slot = other;
		s_meta.flags &= (uint8_t)~RG_META_FLAG_UPGRADE;
		s_meta.boot_count = 0;
		nv::write_meta(&s_meta);
		jump_to_app(rg_slot_base(other));
	}

	serve_forever(false);
}

void loop(void)
{
	/* Unreachable: setup() either jumps into the application or serves the
	 * OTA surface forever. */
}