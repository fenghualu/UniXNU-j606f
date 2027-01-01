// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * j606f Novatek NT36523W touch bring-up probe.
 *
 * Hardware facts (live ZUI 14 DT, j606f-uefi-windows windrv/touch):
 *   QUP0 SE2 host SPI master at 0x04A88000, QUP wrapper at 0x04AC0000,
 *   chip select 1 (novatek@1 on spi@4a88000), SPI pins gpio6/7/71 (data/clk)
 *   and gpio80 (chip select) on the TLMM WEST tile as function qup2 at 6 mA,
 *   interrupt gpio86 (WEST), reset gpio54 (EAST), 9.6 MHz max, no spi-cpha so
 *   mode 0.  GCC: vote register 0x0147900C bits 6/7/8/9/12 (m_ahb/s_ahb/core/
 *   core_2x/se2), SE2 root clock 0x0141F3A4 CBCR, 0x0141F3A8 CMD, 0x0141F3AC
 *   CFG.
 *
 * Protocol: the NT36523 page protocol.  A 0xFF write selects the page with two
 * bytes ((addr >> 15) and (addr >> 7)), a command byte carries bit 7 for
 * writes and bit 7 clear for reads, and read data follows one dummy byte.
 * Chip id at 0x3F004 (six bytes; first byte 0x20/0x0C/0x0B/0x0A/0xFF, last
 * three 0x23 0x65 0x03).  The stock driver downloads "novatek_ts_fw.bin" at
 * every resume through the bootloader (software reset at 0x3F0FE <- 0x69,
 * SPI fast read disabled at 0x3F310 <- 0x00).
 *
 * Stage boot argument j606f-touch=<n> (0/absent: inert):
 *   1  map and vote clocks, configure pins, bring up GENI SPI
 *   2  + identify the controller in mode 0 and mode 3 (bootloader reset +
 *      chip id), record where it stopped
 *   3  + poll the 65-byte event frame (page 0x2FE00, read 0x00)
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <string.h>
#include <vm/vm_kern.h>

#include "GeniSpi.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void IOLog(const char *format, ...);
extern int snprintf(char *buffer, size_t size, const char *format, ...);
extern kern_return_t kernel_thread_start(thread_continue_t continuation,
    void *parameter, thread_t *new_thread);
extern void thread_deallocate(thread_t thread);
extern void thread_terminate(thread_t thread) __attribute__((noreturn));

#define JT_ARG "j606f-touch"

#define JT_GCC_VOTE_PHYS  0x01479000u
#define JT_GCC_QUP_PHYS   0x0141F000u
#define JT_TLMM_WEST_PHYS 0x00500000u
#define JT_TLMM_WEST_SIZE 0x00090000u
#define JT_TLMM_EAST_PHYS 0x00D00000u
#define JT_TLMM_EAST_SIZE 0x00090000u
#define JT_QUP_WRAP_PHYS  0x04AC0000u
#define JT_SE2_PHYS       0x04A88000u
#define JT_SE_SIZE        0x00004000u

#define JT_VOTE_OFF   0x00Cu
#define JT_VOTE_BITS  ((1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 12))
#define JT_CBCR_OFF   (1u << 31)
#define JT_S2_CBCR    0x3A4u
#define JT_S2_RCGRCMD 0x3A8u
#define JT_S2_RCGRCFG 0x3ACu

static const uint32_t jt_spi_pins[4] = { 6u, 7u, 71u, 80u };
#define JT_PIN_IRQ 86u
#define JT_PIN_RST 54u
#define JT_TLMM_CFG_QUP2 0x84u   /* mux qup2 (1) << 2, drive 6 mA (2) << 6 */
#define JT_TLMM_CFG_IRQ  0xC3u   /* mux gpio, pull-up (3), drive 8 mA (3) */
#define JT_TLMM_CFG_RST_OUT 0x2C3u /* gpio, pull-up, drive 8 mA, output enable (1 << 9) */
#define JT_TLMM_INT_CFG_FALL_RAW 0x1Au /* falling edge (2 << 2), polarity (1 << 1), raw latch (1 << 4) */

#define JT_SPI_HZ 9600000u

/* NT36523 page protocol and map. */
#define JT_REG_PAGE 0xFFu
#define JT_PAGE_CHUNK 64u
#define JT_CHIP_ID_ADDR 0x3F004u
#define JT_SWRST_N8_ADDR 0x3F0FEu
#define JT_SPI_RD_FAST_ADDR 0x3F310u
#define JT_EVENT_BUF_ADDR 0x2FE00u
#define JT_FRAME_LEN 65u

static struct {
	uint32_t enabled;
	uint32_t stage;
	int32_t error;
	uint32_t vote, cbcr_mahb, cbcr_sahb, cbcr_s2, rcgrcmd, rcgrcfg;
	uint32_t sclk_hz;
	uint32_t fw_rev, protocol, if_disable, hw_param0, geni_status;
	uint32_t tx_depth;
	uint32_t ids[4][6];
	uint32_t id_ok[4], id_retry[4];
	uint32_t rst_cfg0, rst_io0, rst_cfg1, rst_io1;
	uint32_t irq_cfg, rst_cfg, rst_io;
	uint32_t frames, contacts, read_errors;
	uint8_t last[8];
} jt;

static vm_offset_t jt_vote, jt_qup, jt_west, jt_east, jt_wrap, jt_se;
static struct geni_spi jt_spi;
static bool jt_started;

static uint32_t
jt_rd32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void
jt_wr32(vm_offset_t base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t
jt_geni_rd(void *ctx, uint32_t off)
{
	(void)ctx;
	return jt_rd32(jt_se, off);
}

static void
jt_geni_wr(void *ctx, uint32_t off, uint32_t value)
{
	(void)ctx;
	jt_wr32(jt_se, off, value);
}

static uint32_t
jt_wrap_rd(void *ctx, uint32_t off)
{
	(void)ctx;
	return jt_rd32(jt_wrap, off);
}

static void
jt_delay_us(void *ctx, unsigned int us)
{
	(void)ctx;
	IODelay(us);
}

static int
jt_vote_clocks(void)
{
	uint32_t v;
	unsigned i;

	v = jt_rd32(jt_vote, JT_VOTE_OFF);
	jt_wr32(jt_vote, JT_VOTE_OFF, v | JT_VOTE_BITS);
	for (i = 0u; i < 100u; i++) {
		jt.cbcr_mahb = jt_rd32(jt_qup, 0x004u);
		jt.cbcr_sahb = jt_rd32(jt_qup, 0x008u);
		jt.cbcr_s2 = jt_rd32(jt_qup, JT_S2_CBCR);
		if ((jt.cbcr_mahb & JT_CBCR_OFF) == 0u &&
		    (jt.cbcr_sahb & JT_CBCR_OFF) == 0u &&
		    (jt.cbcr_s2 & JT_CBCR_OFF) == 0u) {
			break;
		}
		IOSleep(1u);
	}
	jt.vote = jt_rd32(jt_vote, JT_VOTE_OFF);
	if (i >= 100u) {
		jt.error = -10;
		return -1;
	}
	/* GPLL0_OUT_AUX2 300 MHz / 3 = 100 MHz; fall back to XO 19.2 MHz. */
	jt.rcgrcfg = jt_rd32(jt_qup, JT_S2_RCGRCFG);
	jt.rcgrcmd = jt_rd32(jt_qup, JT_S2_RCGRCMD);
	jt_wr32(jt_qup, JT_S2_RCGRCFG,
	    (jt.rcgrcfg & ~0x371Fu) | (2u << 8) | 5u);
	jt_wr32(jt_qup, JT_S2_RCGRCMD, jt_rd32(jt_qup, JT_S2_RCGRCMD) | 1u);
	for (i = 0u; i < 100u; i++) {
		jt.rcgrcmd = jt_rd32(jt_qup, JT_S2_RCGRCMD);
		if ((jt.rcgrcmd & 1u) == 0u && (jt.rcgrcmd & 0x80000000u) == 0u) {
			jt.sclk_hz = 100000000u;
			break;
		}
		IOSleep(1u);
	}
	if (i >= 100u) {
		jt_wr32(jt_qup, JT_S2_RCGRCFG, jt.rcgrcfg & ~0x371Fu);
		jt_wr32(jt_qup, JT_S2_RCGRCMD, jt_rd32(jt_qup, JT_S2_RCGRCMD) | 1u);
		for (i = 0u; i < 100u; i++) {
			if ((jt_rd32(jt_qup, JT_S2_RCGRCMD) & 1u) == 0u) {
				break;
			}
			IOSleep(1u);
		}
		jt.sclk_hz = 19200000u;
	}
	jt.rcgrcfg = jt_rd32(jt_qup, JT_S2_RCGRCFG);
	jt.rcgrcmd = jt_rd32(jt_qup, JT_S2_RCGRCMD);
	return 0;
}

static void
jt_pins_init(void)
{
	uint32_t i;
	vm_offset_t pg;

	for (i = 0u; i < 4u; i++) {
		pg = jt_west + 0x1000u * jt_spi_pins[i];
		jt_wr32(pg, 0u, JT_TLMM_CFG_QUP2);
	}
	pg = jt_west + 0x1000u * JT_PIN_IRQ;
	jt_wr32(pg, 0u, JT_TLMM_CFG_IRQ);
	jt.irq_cfg = jt_rd32(pg, 0u);
	jt_wr32(pg, 0x8u, (jt_rd32(pg, 0x8u) & ~0x1Fu) | JT_TLMM_INT_CFG_FALL_RAW);
	jt_wr32(pg, 0xCu, 0u);
	pg = jt_east + 0x1000u * JT_PIN_RST;
	jt.rst_cfg = jt_rd32(pg, 0u);
	jt.rst_io = jt_rd32(pg, 0x4u);
}

static void
jt_reset_pin(void)
{
	vm_offset_t pg = jt_east + 0x1000u * JT_PIN_RST;

	jt.rst_cfg0 = jt_rd32(pg, 0u);
	jt.rst_io0 = jt_rd32(pg, 0x4u);
	/* GPIO mode, output, pull-up, 8 mA; then high/low/high pulse so
	 * either active polarity receives a rising edge.  Output value is
	 * bit 1 of GPIO_IN_OUT on bengal. */
	jt_wr32(pg, 0u, JT_TLMM_CFG_RST_OUT);
	jt_wr32(pg, 0x4u, 0x2u);
	IOSleep(12u);
	jt_wr32(pg, 0x4u, 0x0u);
	IOSleep(12u);
	jt_wr32(pg, 0x4u, 0x2u);
	IOSleep(12u);
	jt.rst_cfg1 = jt_rd32(pg, 0u);
	jt.rst_io1 = jt_rd32(pg, 0x4u);
}

static int
jt_spi_init(void)
{
	int rc;

	jt_spi.se.ctx = NULL;
	jt_spi.se.rd = jt_geni_rd;
	jt_spi.se.wr = jt_geni_wr;
	jt_spi.se.delay_us = jt_delay_us;
	jt_spi.wrapper.ctx = NULL;
	jt_spi.wrapper.rd = jt_wrap_rd;
	jt_spi.wrapper.wr = NULL;
	jt_spi.wrapper.delay_us = NULL;
	jt_spi.poll_limit = 200000u;
	jt_spi.poll_only = 1;
	rc = geni_spi_read_info(&jt_spi);
	if (rc != 0) {
		jt.error = -20 + rc;
		return -1;
	}
	jt.fw_rev = jt_spi.info.fw_revision;
	jt.protocol = jt_spi.info.protocol;
	jt.if_disable = jt_spi.info.if_disable;
	jt.hw_param0 = jt_spi.info.hw_param0;
	jt.geni_status = jt_spi.info.geni_status;
	jt.tx_depth = jt_spi.info.tx_fifo_depth;
	rc = geni_spi_init(&jt_spi);
	if (rc != 0) {
		jt_spi.allow_fifo_disabled = 1;
		rc = geni_spi_init(&jt_spi);
		if (rc != 0) {
			jt.error = -30 + rc;
			return -1;
		}
	}
	rc = geni_spi_setup(&jt_spi, 0u, 1u);
	if (rc != 0) {
		jt.error = -40 + rc;
		return -1;
	}
	rc = geni_spi_set_clock(&jt_spi, JT_SPI_HZ, jt.sclk_hz, 0u);
	if (rc != 0) {
		jt.error = -50 + rc;
		return -1;
	}
	return 0;
}

/* NT36523 page protocol over the GENI master. */
static int
jt_spi_write(uint8_t command, const uint8_t *data, uint32_t len)
{
	uint8_t frame[1u + JT_PAGE_CHUNK];

	if (len > JT_PAGE_CHUNK) {
		return -1;
	}
	frame[0] = (uint8_t)(command | 0x80u);
	if (len != 0u) {
		memcpy(&frame[1], data, len);
	}
	return geni_spi_transfer(&jt_spi, frame, NULL, 1u + len, 0) == 0 ?
	    0 : -1;
}

static int
jt_spi_read(uint8_t command, uint8_t *data, uint32_t len)
{
	uint8_t tx[2u + JT_FRAME_LEN];
	uint8_t rx[2u + JT_FRAME_LEN];
	uint32_t at;

	if (len > JT_FRAME_LEN) {
		return -1;
	}
	memset(tx, 0, sizeof(tx));
	tx[0] = (uint8_t)(command & 0x7Fu);
	if (geni_spi_transfer(&jt_spi, tx, rx, 2u + len, 0) != 0) {
		return -1;
	}
	for (at = 0u; at < len; at++) {
		data[at] = rx[2u + at];
	}
	return 0;
}

static int
jt_set_page(uint32_t addr)
{
	uint8_t page[2];

	page[0] = (uint8_t)((addr >> 15) & 0xFFu);
	page[1] = (uint8_t)((addr >> 7) & 0xFFu);
	return jt_spi_write(JT_REG_PAGE, page, 2u);
}

static int
jt_read_addr(uint32_t addr, uint8_t *data, uint32_t len)
{
	if (jt_set_page(addr) != 0) {
		return -1;
	}
	return jt_spi_read((uint8_t)(addr & 0x7Fu), data, len);
}

static int
jt_write_addr_u8(uint32_t addr, uint8_t value)
{
	uint8_t data = value;

	if (jt_set_page(addr) != 0) {
		return -1;
	}
	return jt_spi_write((uint8_t)(addr & 0x7Fu), &data, 1u);
}

static int
jt_bootloader_reset(void)
{
	if (jt_write_addr_u8(JT_SWRST_N8_ADDR, 0x69u) != 0) {
		return -1;
	}
	IOSleep(6u);
	return jt_write_addr_u8(JT_SPI_RD_FAST_ADDR, 0x00u);
}

static int
jt_id_valid(const uint32_t id[6])
{
	if (id[3] != 0x23u || id[4] != 0x65u || id[5] != 0x03u) {
		return 0;
	}
	return id[0] == 0x20u || id[0] == 0x0Cu || id[0] == 0x0Bu ||
	    id[0] == 0x0Au || id[0] == 0xFFu;
}

static int
jt_identify(unsigned slot)
{
	static const uint8_t probe_cs[4] = { 1u, 0u, 1u, 0u };
	static const uint8_t probe_mode[4] = { 0u, 0u, 3u, 3u };
	uint8_t bytes[6];
	uint32_t attempt;
	int valid = 0;

	if (geni_spi_setup(&jt_spi, probe_mode[slot], probe_cs[slot]) != 0) {
		return -1;
	}
	for (attempt = 0u; attempt < 3u; attempt++) {
		if (jt_bootloader_reset() != 0) {
			continue;
		}
		if (jt_read_addr(JT_CHIP_ID_ADDR, bytes, 6u) != 0) {
			continue;
		}
		jt.id_ok[slot] = 1u;
		for (unsigned i = 0u; i < 6u; i++) {
			jt.ids[slot][i] = bytes[i];
		}
		jt.id_retry[slot] = attempt + 1u;
		if (jt_id_valid(jt.ids[slot])) {
			valid = 1;
			break;
		}
		IOSleep(10u);
	}
	return valid ? 0 : -1;
}

static void
jt_poll_frames_once(void)
{
	uint8_t frame[JT_FRAME_LEN];
	uint32_t i, count;

	if (jt_set_page(JT_EVENT_BUF_ADDR) != 0) {
		jt.read_errors++;
		return;
	}
	/* After the page select the frame is the read at index 0x00. */
	if (jt_spi_read(0x00u, frame, JT_FRAME_LEN) != 0) {
		jt.read_errors++;
		return;
	}
	jt.frames++;
	for (i = 0u; i < 8u; i++) {
		jt.last[i] = frame[i];
	}
	/* 10 points x 6 bytes: id/status word, x hi/lo, y hi/lo. */
	count = 0u;
	for (i = 0u; i < 10u; i++) {
		const uint8_t *p = &frame[1u + i * 6u];
		uint32_t status = p[0] & 0x07u;
		if (status == 0x01u || status == 0x02u) {
			count++;
		}
	}
	jt.contacts = count;
}

static void
jt_work_thread(void *arg, wait_result_t wait_result)
{
	uint32_t stage;
	unsigned slot;
	int any_ok = 0;
	(void)arg;
	(void)wait_result;

	stage = jt.enabled;
	jt.stage = 1u;
	jt_vote = ml_io_map(JT_GCC_VOTE_PHYS, 0x1000u);
	jt_qup = ml_io_map(JT_GCC_QUP_PHYS, 0x1000u);
	jt_west = ml_io_map(JT_TLMM_WEST_PHYS, JT_TLMM_WEST_SIZE);
	jt_east = ml_io_map(JT_TLMM_EAST_PHYS, JT_TLMM_EAST_SIZE);
	jt_wrap = ml_io_map(JT_QUP_WRAP_PHYS, 0x1000u);
	jt_se = ml_io_map(JT_SE2_PHYS, JT_SE_SIZE);
	if (jt_vote == 0u || jt_qup == 0u || jt_west == 0u || jt_east == 0u ||
	    jt_wrap == 0u || jt_se == 0u) {
		jt.error = -60;
		goto out;
	}
	jt.stage = 2u;
	if (jt_vote_clocks() != 0) {
		goto out;
	}
	jt.stage = 3u;
	jt_pins_init();
	if (jt_spi_init() != 0) {
		goto out;
	}
	jt.stage = 4u;
	if (stage < 2u) {
		goto out;
	}
	jt.stage = 5u;
	jt.error = 0;
	jt_reset_pin();
	for (slot = 0u; slot < 4u; slot++) {
		if (jt_identify(slot) == 0) {
			any_ok = 1;
		} else if (jt.error == 0) {
			jt.error = -70 - (int)slot;
		}
	}
	jt.stage = 6u;
	{
		char line[240];
		unsigned used = 0u;
		used += (unsigned)snprintf(line + used, sizeof(line) - used,
		    "J606F-TOUCH rst=%x/%x->%x/%x id_cs1m0=%02x%02x%02x%02x%02x%02x",
		    jt.rst_cfg0, jt.rst_io0, jt.rst_cfg1, jt.rst_io1,
		    jt.ids[0][0], jt.ids[0][1], jt.ids[0][2],
		    jt.ids[0][3], jt.ids[0][4], jt.ids[0][5]);
		used += (unsigned)snprintf(line + used, sizeof(line) - used,
		    " cs0m0=%02x%02x%02x%02x%02x%02x cs1m3=%02x%02x%02x%02x%02x%02x"
		    " err=%d sclk=%u",
		    jt.ids[1][0], jt.ids[1][1], jt.ids[1][2],
		    jt.ids[1][3], jt.ids[1][4], jt.ids[1][5],
		    jt.ids[2][0], jt.ids[2][1], jt.ids[2][2],
		    jt.ids[2][3], jt.ids[2][4], jt.ids[2][5],
		    (int)jt.error, jt.sclk_hz / 1000u);
		IOLog("%s\n", line);
	}
	if (stage < 3u) {
		goto out;
	}
	if (!any_ok) {
		jt.stage = 7u;
		goto out;
	}
	jt.stage = 8u;
	for (;;) {
		jt_poll_frames_once();
		IOSleep(16u);
	}
out:
	jt.stage = jt.stage | 0x80u;
	thread_terminate(current_thread());
}

void
j606f_touch_probe(void)
{
	thread_t thread = NULL;
	uint32_t enabled = 0u;

	if (jt_started) {
		return;
	}
	jt_started = true;
	if (!PE_parse_boot_argn(JT_ARG, &enabled, sizeof(enabled)) ||
	    enabled == 0u) {
		return;
	}
	jt.enabled = enabled;
	if (kernel_thread_start(jt_work_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		jt.error = -1;
	}
}

unsigned
j606f_touch_diag(char *out, unsigned cap)
{
	if (out == 0 || cap < 64u) {
		return 0u;
	}
	if (jt.enabled == 0u) {
		out[0] = 0;
		return 0u;
	}
	return (unsigned)snprintf(out, cap,
	    "jt=%x/%x/%d r=%x%x>%x%x"
	    " i01=%02x%02x%02x%02x%02x%02x.%u.%u"
	    " i00=%02x%02x%02x%02x%02x%02x.%u.%u"
	    " i31=%02x%02x%02x%02x%02x%02x.%u.%u"
	    " i30=%02x%02x%02x%02x%02x%02x.%u.%u"
	    " g=%x/%x/%x f=%u c=%u e=%u",
	    jt.enabled, jt.stage, (int)jt.error,
	    jt.rst_cfg0, jt.rst_io0, jt.rst_cfg1, jt.rst_io1,
	    jt.ids[0][0], jt.ids[0][1], jt.ids[0][2],
	    jt.ids[0][3], jt.ids[0][4], jt.ids[0][5],
	    jt.id_ok[0], jt.id_retry[0],
	    jt.ids[1][0], jt.ids[1][1], jt.ids[1][2],
	    jt.ids[1][3], jt.ids[1][4], jt.ids[1][5],
	    jt.id_ok[1], jt.id_retry[1],
	    jt.ids[2][0], jt.ids[2][1], jt.ids[2][2],
	    jt.ids[2][3], jt.ids[2][4], jt.ids[2][5],
	    jt.id_ok[2], jt.id_retry[2],
	    jt.ids[3][0], jt.ids[3][1], jt.ids[3][2],
	    jt.ids[3][3], jt.ids[3][4], jt.ids[3][5],
	    jt.id_ok[3], jt.id_retry[3],
	    jt.fw_rev, jt.protocol, jt.if_disable,
	    jt.frames, jt.contacts, jt.read_errors);
}
