// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * j606f Novatek NT36523W touch driver probe.
 *
 * Hardware facts (live ZUI 14 DT, j606f-uefi-windows windrv/touch):
 *   QUP0 SE2 host SPI master at 0x04A88000, QUP wrapper at 0x04AC0000,
 *   GPIO pins gpio6/7/71/80 on the TLMM WEST tile as function qup2 at 6 mA,
 *   interrupt gpio86 (WEST), reset gpio54 (EAST), 9.6 MHz max, mode 0.
 *   GCC: vote register 0x0147900C bits 6/7/8/9/12, SE2 root clock 0x0141F3A4
 *   CBCR, 0x0141F3A8 CMD, 0x0141F3AC CFG.
 *
 * The NT36523W this board mounts answers on chip select 0 (CS0, mode 0);
 * the CS1 node in the stock DT returns 0xff.  Its firmware is host
 * downloaded: after bootloader reset the driver writes the ILM, DLM and the
 * two header partitions from "novatek_ts_fw.bin" and releases the boot
 * ready bit; the controller then reports reset state 0xA0..0xAF and publishes
 * 65-byte event frames at page 0x2FE00.
 *
 * Stage boot argument j606f-touch=<n> (0/absent: inert):
 *   1  map and vote clocks, configure pins, bring up GENI SPI
 *   2  + identify the controller (reset pulse, chip id, 4 CS/mode combos)
 *   3  + download the firmware blob, boot it, poll the event buffer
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
extern void j606f_hid_start(void) __attribute__((weak_import));
extern volatile int j606f_hid_state[8];
extern volatile uint32_t native_hid_input_events[8];

/* Embedded firmware image (package/novatek_ts_fw.bin, linked by
 * scripts/build-j606f-novatek.py). */
extern const unsigned char j606f_novatek_fw[];
extern const unsigned long j606f_novatek_fw_len;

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
#define JT_TLMM_CFG_RST_OUT 0x2C3u /* gpio, pull-up, drive 8 mA, output enable */
#define JT_TLMM_INT_CFG_FALL_RAW 0x1Au /* falling edge, polarity, raw latch */

#define JT_SPI_HZ 9600000u
#define JT_SPI_MODE 0u
#define JT_SPI_CS 0u

/* NT36523 page protocol and map. */
#define JT_REG_PAGE 0xFFu
#define JT_PAGE_CHUNK 4096u
#define JT_CHIP_ID_ADDR 0x3F004u
#define JT_SWRST_N8_ADDR 0x3F0FEu
#define JT_SPI_RD_FAST_ADDR 0x3F310u
#define JT_EVENT_BUF_ADDR 0x2FE00u
#define JT_FRAME_LEN 65u

/* Host-download mapping (NT36523_memory_map in the vendor driver). */
#define JT_BOOT_RDY_ADDR 0x3F10Du
#define JT_TX_AUTO_COPY_ADDR 0x3F7E8u
#define JT_SPI_DMA_TX_ADDR 0x3F7F1u
#define JT_BLD_CRC_EN_ADDR 0x3F30Eu
#define JT_BLD_CRC_FLAG_ADDR 0x3F133u
#define JT_ILM_DES_ADDR 0x3F128u
#define JT_ILM_LEN_ADDR 0x3F118u
#define JT_ILM_CRC_ADDR 0x3F100u
#define JT_DLM_DES_ADDR 0x3F12Cu
#define JT_DLM_LEN_ADDR 0x3F130u
#define JT_DLM_CRC_ADDR 0x3F104u
#define JT_EVENT_RESET_COMPLETE 0x60u
#define JT_EVENT_HOST_CMD 0x50u
#define JT_EVENT_FWINFO 0x78u
#define JT_CMD_FW_CRC_ENABLE 0xAEu
#define JT_RESET_STATE_INIT 0xA0u
#define JT_RESET_STATE_MAX 0xAFu
#define JT_FLASH_SECTOR 4096u
#define JT_FW_HEADER_MIN 0x30u
#define JT_FW_MAX_PARTITIONS 32u

struct jt_bin {
	uint32_t bin;
	uint32_t sram;
	uint32_t size;
	uint32_t crc;
};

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
	uint32_t parts, cascade;
	uint32_t fw_ok, fw_ver, max_x, max_y, reset_state0, crc_flag;
	uint32_t tx_copy, tx_dma, tx_wait_ms;
	uint32_t wr_part, wr_off, wr_chunks;
	int32_t last_rc;
	uint32_t last_len;
	uint32_t g_ilm, r_ilm, g_dlm, r_dlm, rdback, boot_attempts;
	uint32_t cb[4];          /* readback: ILM des/len, DLM des/len */
	uint32_t vm, va;         /* full SRAM verify: mismatches, first addr */
	uint32_t vm1, va1;       /* same, from attempt 1 */
	uint32_t chunk;          /* write chunk for current attempt */
	uint32_t frames, contacts, read_errors, px, py, last_contacts;
	uint8_t last[8];
} jt;

static struct jt_bin jt_bin[JT_FW_MAX_PARTITIONS];
static vm_offset_t jt_vote, jt_qup, jt_west, jt_east, jt_wrap, jt_se;
static struct geni_spi jt_spi;
static bool jt_started;

/* Touch ring read by NativeHidInput (ShengHidInput); weak so a build
 * without the HID archive still links this driver. */
volatile uint32_t native_touch_seq __attribute__((weak));
volatile uint32_t native_touch_count __attribute__((weak));
volatile int native_touch_ids[12] __attribute__((weak));
volatile int native_touch_xs[12] __attribute__((weak));
volatile int native_touch_ys[12] __attribute__((weak));
volatile uint32_t native_touch_hid_reports __attribute__((weak));
volatile uint32_t native_touch_edge_stats[4] __attribute__((weak));
static void (*jt_touch_sink)(void *);
static void *jt_touch_sink_ctx;

void
native_touch_set_sink(void (*sink)(void *), void *context)
{
	jt_touch_sink = sink;
	jt_touch_sink_ctx = context;
}

static void
jt_touch_notify(void)
{
	void (*sink)(void *);

	sink = jt_touch_sink;
	if (sink != NULL) {
		sink(jt_touch_sink_ctx);
	}
}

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
	rc = geni_spi_setup(&jt_spi, JT_SPI_MODE, JT_SPI_CS);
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
/* One writer (the touch thread), so a static staging buffer is safe and
 * keeps the 4 KiB transfer area off the kernel stack. */
static uint8_t jt_tx_frame[1u + JT_PAGE_CHUNK];

static int
jt_spi_write(uint8_t command, const uint8_t *data, uint32_t len)
{
	uint8_t *frame = jt_tx_frame;

	if (len > JT_PAGE_CHUNK) {
		return -1;
	}
	frame[0] = (uint8_t)(command | 0x80u);
	if (len != 0u) {
		memcpy(&frame[1], data, len);
	}
	jt.last_len = 1u + len;
	jt.last_rc = geni_spi_transfer(&jt_spi, frame, NULL, 1u + len, 0);
	return jt.last_rc == 0 ? 0 : -1;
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
jt_write_addr(uint32_t addr, const uint8_t *data, uint32_t len)
{
	if (jt_set_page(addr) != 0) {
		return -1;
	}
	return jt_spi_write((uint8_t)(addr & 0x7Fu), data, len);
}

static int
jt_write_addr_u8(uint32_t addr, uint8_t value)
{
	return jt_write_addr(addr, &value, 1u);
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
jt_read_addr_u8(uint32_t addr, uint8_t *value)
{
	return jt_read_addr(addr, value, 1u);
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
	static const uint8_t probe_cs[4] = { 0u, 0u, 1u, 1u };
	static const uint8_t probe_mode[4] = { 0u, 3u, 0u, 3u };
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

/* Firmware package parsing and host download (NT36523, hw_crc path). */
static uint32_t
jt_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t
jt_image_bytes(const uint8_t *data, uint32_t size)
{
	uint32_t sectors = size / JT_FLASH_SECTOR;

	while (sectors > 0u) {
		const uint8_t *flag = data + sectors * JT_FLASH_SECTOR - 3u;

		if ((flag[0] == 'N' && flag[1] == 'V' && flag[2] == 'T') ||
		    (flag[0] == 'M' && flag[1] == 'O' && flag[2] == 'D')) {
			return sectors * JT_FLASH_SECTOR;
		}
		sectors--;
	}
	return 0u;
}

static int
jt_parse_blob(const uint8_t *data, uint32_t size)
{
	uint32_t need, base, end, info = 0u, ovly, parts, pos, index;
	uint32_t found_header = 0u;

	need = jt_image_bytes(data, size);
	if (need == 0u) {
		return -1;
	}
	base = need - JT_FLASH_SECTOR;
	if ((uint8_t)(data[base] + data[base + 1u]) != 0xFFu) {
		return -1;
	}
	end = jt_le32(data);
	if (end < JT_FW_HEADER_MIN || end > need) {
		return -1;
	}
	jt.cascade = (data[0x20u] & 0x02u) ? 1u : 0u;
	if (jt.cascade != 0u) {
		for (pos = 0x30u; pos < end / 2u; pos += 0x10u) {
			info++;
		}
		info++;
	} else {
		for (pos = 0x30u; pos < end; pos += 0x10u) {
			info++;
		}
	}
	ovly = (data[0x28u] & 0x10u) ? (data[0x28u] & 0x0Fu) : 0u;
	parts = 2u + info + ovly;
	if (parts > JT_FW_MAX_PARTITIONS) {
		return -1;
	}
	memset(jt_bin, 0, sizeof(jt_bin));
	for (index = 0u; index < 2u; index++) {
		jt_bin[index].bin = jt_le32(data + index * 12u);
		jt_bin[index].sram = jt_le32(data + 4u + index * 12u);
		jt_bin[index].size = jt_le32(data + 8u + index * 12u);
		jt_bin[index].crc = jt_le32(data + 0x18u + index * 4u);
	}
	pos = 0u;
	for (index = 2u; index < 2u + info; index++) {
		if (found_header == 0u) {
			pos = 0x30u + 0x10u * (index - 2u);
		} else if (jt.cascade != 0u) {
			pos = end - 0x10u;
		}
		jt_bin[index].sram = jt_le32(data + pos);
		jt_bin[index].size = jt_le32(data + pos + 4u);
		jt_bin[index].bin = jt_le32(data + pos + 8u);
		jt_bin[index].crc = jt_le32(data + pos + 12u);
		if ((jt_bin[index].bin < end) && (jt_bin[index].size != 0u)) {
			found_header = 1u;
		}
	}
	for (index = 2u + info; index < parts; index++) {
		uint32_t n = index - 2u - info;
		uint32_t at = jt_bin[1].bin + 0x10u * n;

		if (at + 16u > need) {
			return -1;
		}
		jt_bin[index].sram = jt_le32(data + at);
		jt_bin[index].size = jt_le32(data + at + 4u);
		jt_bin[index].bin = jt_le32(data + at + 8u);
		jt_bin[index].crc = jt_le32(data + at + 12u);
	}
	for (index = 0u; index < parts; index++) {
		if ((jt_bin[index].bin > need) ||
		    (jt_bin[index].size > need - jt_bin[index].bin)) {
			return -1;
		}
	}
	jt.parts = parts;
	return 0;
}

static int
jt_write_sram(const struct jt_bin *part, const uint8_t *data)
{
	uint32_t offset = 0u;
	static uint8_t chunk[JT_PAGE_CHUNK];

	/* The controller checksums size+1 bytes; that trailing byte comes from
	 * the image, as the vendor driver writes it. */
	while (offset <= part->size) {
		uint32_t chunk_len = jt.chunk != 0u ? jt.chunk : 63u;
		uint32_t left = part->size + 1u - offset;
		uint32_t page_rem = 128u - ((part->sram + offset) & 0x7Fu);
		uint32_t take = left;

		/* Chunks must never cross the controller's 128-byte address page:
		 * a crossing write lands in the wrong SRAM page and fails the
		 * hardware CRC. Cap by the bytes left in the current page. */
		if (take > chunk_len) {
			take = chunk_len;
		}
		if (take > page_rem) {
			take = page_rem;
		}

		memset(chunk, 0, sizeof(chunk));
		memcpy(chunk, data + part->bin + offset, take);
		jt.wr_off = offset;
		jt.wr_chunks++;
		if (jt_write_addr(part->sram + offset, chunk, take) != 0) {
			return -1;
		}
		offset += take;
	}
	return 0;
}

static int
jt_set_crc_bank(uint32_t des, uint32_t len_reg, uint32_t sum_reg,
    const struct jt_bin *part)
{
	uint8_t buf[4];

	buf[0] = (uint8_t)part->sram;
	buf[1] = (uint8_t)(part->sram >> 8);
	buf[2] = (uint8_t)(part->sram >> 16);
	if (jt_write_addr(des, buf, 3u) != 0) {
		return -1;
	}
	buf[0] = (uint8_t)part->size;
	buf[1] = (uint8_t)(part->size >> 8);
	buf[2] = (uint8_t)((part->size >> 16) & 0x01u);
	if (jt_write_addr(len_reg, buf, 3u) != 0) {
		return -1;
	}
	buf[0] = (uint8_t)part->crc;
	buf[1] = (uint8_t)(part->crc >> 8);
	buf[2] = (uint8_t)(part->crc >> 16);
	buf[3] = (uint8_t)(part->crc >> 24);
	return jt_write_addr(sum_reg, buf, 4u);
}

static int
jt_wait_dma_tx(void)
{
	uint32_t at;
	uint8_t value;

	for (at = 0u; at < 200u; at++) {
		if (jt_read_addr_u8(JT_SPI_DMA_TX_ADDR, &value) != 0) {
			return -1;
		}
		if (value == 0u) {
			return 0;
		}
		IOSleep(1u);
	}
	return -1;
}

/* Byte-for-byte check of everything written into SRAM, read back in
 * 64-byte halves that never cross the 128-byte index window. */
static uint32_t
jt_expected_within(uint32_t addr)
{
	uint32_t index;

	for (index = 0u; index < jt.parts; index++) {
		const struct jt_bin *part = &jt_bin[index];
		uint32_t len;

		if (part->size == 0u) {
			continue;
		}
		len = part->size + 1u;
		if (addr >= part->sram && addr - part->sram < len) {
			return index;
		}
	}
	return 0xFFFFFFFFu;
}

static void
jt_verify_image(const uint8_t *data)
{
	uint32_t page, half, k;

	jt.vm = 0u;
	jt.va = 0xFFFFFFFFu;
	for (page = 0u; page < (0x2C000u / 128u); page++) {
		uint32_t base = page * 128u;

		if (jt_expected_within(base) == 0xFFFFFFFFu &&
		    jt_expected_within(base + 127u) == 0xFFFFFFFFu) {
			continue;
		}
		for (half = 0u; half < 2u; half++) {
			uint8_t rb[64];
			uint32_t addr = base + half * 64u;

			if (jt_read_addr(addr, rb, 64u) != 0) {
				jt.vm += 64u;
				if (jt.va == 0xFFFFFFFFu) {
					jt.va = addr;
				}
				continue;
			}
			if (jt_expected_within(addr) == 0xFFFFFFFFu &&
			    jt_expected_within(addr + 63u) == 0xFFFFFFFFu) {
				continue;
			}
			for (k = 0u; k < 64u; k++) {
				uint32_t index = jt_expected_within(addr + k);

				if (index == 0xFFFFFFFFu) {
					continue;
				}
				if (rb[k] != data[jt_bin[index].bin +
				    (addr + k - jt_bin[index].sram)]) {
					jt.vm++;
					if (jt.va == 0xFFFFFFFFu) {
						jt.va = addr + k;
					}
				}
			}
		}
	}
}

static uint32_t
jt_read_bank24(uint32_t addr)
{
	uint8_t b[3];

	memset(b, 0, sizeof(b));
	(void)jt_read_addr(addr, b, 3u);
	return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
	    ((uint32_t)b[2] << 16);
}

static int
jt_boot(const uint8_t *data)
{
	uint32_t index;
	uint32_t at;
	uint8_t value;
	uint8_t state[5];
	uint8_t fw[2];

	jt.error = -31;
	if (jt_bootloader_reset() != 0) {
		return -1;
	}
	jt.error = -32;
	if (jt_set_crc_bank(JT_ILM_DES_ADDR, JT_ILM_LEN_ADDR,
	    JT_ILM_CRC_ADDR, &jt_bin[0]) != 0 ||
	    jt_set_crc_bank(JT_DLM_DES_ADDR, JT_DLM_LEN_ADDR,
	    JT_DLM_CRC_ADDR, &jt_bin[1]) != 0) {
		return -1;
	}
	jt.cb[0] = jt_read_bank24(JT_ILM_DES_ADDR);
	jt.cb[1] = jt_read_bank24(JT_ILM_LEN_ADDR);
	jt.cb[2] = jt_read_bank24(JT_DLM_DES_ADDR);
	jt.cb[3] = jt_read_bank24(JT_DLM_LEN_ADDR);
	if (jt.cascade != 0u) {
		if (jt_write_addr_u8(JT_TX_AUTO_COPY_ADDR, 0x69u) != 0) {
			return -1;
		}
	}
	jt.error = -33;
	for (index = 0u; index < jt.parts; index++) {
		if (jt_bin[index].size == 0u) {
			continue;
		}
		jt.wr_part = index;
		jt.wr_off = 0u;
		if (jt_write_sram(&jt_bin[index], data) != 0) {
			return -1;
		}
	}
	jt.error = -38;
	if (jt.cascade != 0u && jt_wait_dma_tx() != 0) {
		return -1;
	}
	jt.error = -34;
	jt_verify_image(data);
	jt.rdback = (jt.vm == 0u) ? 0u : 1u;
	if (jt.boot_attempts == 1u) {
		jt.vm1 = jt.vm;
		jt.va1 = jt.va;
	}
	if (jt_read_addr_u8(JT_BLD_CRC_EN_ADDR, &value) != 0) {
		return -1;
	}
	value |= 0x80u;
	if (jt_write_addr_u8(JT_BLD_CRC_EN_ADDR, value) != 0) {
		return -1;
	}
	if (jt_write_addr_u8(JT_EVENT_BUF_ADDR | JT_EVENT_RESET_COMPLETE,
	    0x00u) != 0 ||
	    jt_write_addr_u8(JT_EVENT_BUF_ADDR | JT_EVENT_HOST_CMD,
	    JT_CMD_FW_CRC_ENABLE) != 0 ||
	    jt_write_addr_u8(JT_BOOT_RDY_ADDR, 0x01u) != 0) {
		return -1;
	}
	IOSleep(15u);
	jt.error = -35;
	jt.reset_state0 = 0u;
	jt.tx_wait_ms = 0u;
	for (at = 0u; at < 50u; at++) {
		if (jt_read_addr(JT_EVENT_BUF_ADDR | JT_EVENT_RESET_COMPLETE,
		    state, sizeof(state)) == 0) {
			jt.reset_state0 = state[0];
			if (state[0] >= JT_RESET_STATE_INIT &&
			    state[0] <= JT_RESET_STATE_MAX) {
				break;
			}
		}
		IOSleep(10u);
		jt.tx_wait_ms += 10u;
	}
	if (jt_read_addr_u8(JT_BLD_CRC_FLAG_ADDR, &value) == 0) {
		jt.crc_flag = value;
	}
	{
		uint8_t c[4];

		if (jt_read_addr(JT_ILM_CRC_ADDR, c, 4u) == 0) {
			jt.g_ilm = jt_le32(c);
		}
		if (jt_read_addr(0x3F120u, c, 4u) == 0) {
			jt.r_ilm = jt_le32(c);
		}
		if (jt_read_addr(JT_DLM_CRC_ADDR, c, 4u) == 0) {
			jt.g_dlm = jt_le32(c);
		}
		if (jt_read_addr(0x3F124u, c, 4u) == 0) {
			jt.r_dlm = jt_le32(c);
		}
	}
	if (jt_read_addr_u8(JT_TX_AUTO_COPY_ADDR, &value) == 0) {
		jt.tx_copy = value;
	}
	if (jt_read_addr_u8(JT_SPI_DMA_TX_ADDR, &value) == 0) {
		jt.tx_dma = value;
	}
	if (jt_read_addr(JT_EVENT_BUF_ADDR | JT_EVENT_FWINFO, fw,
	    sizeof(fw)) == 0 && (uint8_t)(fw[0] + fw[1]) == 0xFFu) {
		jt.fw_ok = 1u;
		jt.fw_ver = fw[0];
	}
	if (jt.reset_state0 < JT_RESET_STATE_INIT ||
	    jt.reset_state0 > JT_RESET_STATE_MAX) {
		jt.error = -36;
		return -1;
	}
	jt.error = -37;
	{
		uint8_t info[38];
		uint32_t tries;

		for (tries = 0u; tries < 4u; tries++) {
			if (jt_read_addr(JT_EVENT_BUF_ADDR | JT_EVENT_FWINFO,
			    info, sizeof(info)) != 0) {
				return -1;
			}
			if ((uint8_t)(info[0] + info[1]) == 0xFFu) {
				jt.fw_ver = info[0];
				jt.max_x = ((uint32_t)info[4] << 8) | info[5];
				jt.max_y = ((uint32_t)info[6] << 8) | info[7];
				break;
			}
			IOSleep(10u);
		}
	}
	if (jt.max_x == 0u || jt.max_y == 0u) {
		jt.max_x = 1200u;
		jt.max_y = 2000u;
	}
	if (jt_set_page(JT_EVENT_BUF_ADDR) != 0) {
		return -1;
	}
	jt.error = 0;
	return 0;
}

static void
jt_publish_contacts(const uint8_t *frame)
{
	int ids[10], xs[10], ys[10];
	uint32_t count = 0u, i;

	for (i = 0u; i < 10u; i++) {
		const uint8_t *p = &frame[6u * i];
		uint32_t id = p[0] >> 3;
		uint32_t status = p[0] & 0x07u;
		uint32_t x, y;

		if (id == 0u || id > 10u) {
			continue;
		}
		if (status != 0x01u && status != 0x02u) {
			continue;
		}
		x = ((uint32_t)p[1] << 4) | (p[3] >> 4);
		y = ((uint32_t)p[2] << 4) | (p[3] & 0x0Fu);
		if (jt.max_x == 0u) {
			jt.max_x = 1200u;
		}
		if (jt.max_y == 0u) {
			jt.max_y = 2000u;
		}
		if (x >= jt.max_x || y >= jt.max_y) {
			continue;
		}
		ids[count] = (int)id;
		xs[count] = (int)(x * 30479u / jt.max_x);
		ys[count] = (int)(y * 20319u / jt.max_y);
		count++;
	}
	if (count == 0u && jt.last_contacts == 0u) {
		return;
	}
	jt.last_contacts = count;
	{
		uint32_t seq = native_touch_seq;

		native_touch_seq = seq | 1u;
		__asm__ volatile("dmb ish" ::: "memory");
		for (i = 0u; i < count; i++) {
			native_touch_ids[i] = ids[i];
			native_touch_xs[i] = xs[i];
			native_touch_ys[i] = ys[i];
		}
		native_touch_count = count;
		__asm__ volatile("dmb ish" ::: "memory");
		native_touch_seq = (seq + 2u) & ~1u;
	}
	jt_touch_notify();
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
	if (jt_spi_read(0x00u, frame, JT_FRAME_LEN) != 0) {
		jt.read_errors++;
		return;
	}
	jt.frames++;
	for (i = 0u; i < 8u; i++) {
		jt.last[i] = frame[i];
	}
	/* 10 points x 6 bytes at payload offset 6*i (point_data[1 + 6*i] in
	 * the vendor driver): id/status, x hi, y hi, x/y low nibbles,
	 * width, pressure. */
	count = 0u;
	for (i = 0u; i < 10u; i++) {
		const uint8_t *p = &frame[6u * i];
		uint32_t id = p[0] >> 3;
		uint32_t status = p[0] & 0x07u;

		if (id == 0u || id > 10u) {
			continue;
		}
		if (status != 0x01u && status != 0x02u) {
			continue;
		}
		if (count == 0u) {
			jt.px = ((uint32_t)p[1] << 4) | (p[3] >> 4);
			jt.py = ((uint32_t)p[2] << 4) | (p[3] & 0x0Fu);
		}
		count++;
	}
	jt.contacts = count;
	jt_publish_contacts(frame);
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
	if (stage < 3u) {
		goto out;
	}
	if (!any_ok) {
		jt.stage = 7u;
		goto out;
	}
	jt.stage = 8u;
	jt.error = 0;
	if (jt_parse_blob(j606f_novatek_fw, (uint32_t)j606f_novatek_fw_len) != 0) {
		jt.error = -80;
		goto out;
	}
	jt.stage = 9u;
	{
		static const unsigned bmodes[3] = { 0u, 0u, 3u };
		static const uint32_t bhzs[3] = {
			9600000u, 4800000u, 4800000u
		};
		static const uint32_t chunks[3] = { 63u, 16u, 32u };
		unsigned a;
		int ok = -1;

		jt.boot_attempts = 0u;
		for (a = 0u; a < 3u; a++) {
			jt.boot_attempts = a + 1u;
			jt.chunk = chunks[a];
			jt.wr_chunks = 0u;
			(void)geni_spi_setup(&jt_spi, bmodes[a], JT_SPI_CS);
			(void)geni_spi_set_clock(&jt_spi, bhzs[a], jt.sclk_hz, 0u);
			ok = jt_boot(j606f_novatek_fw);
			if (ok == 0) {
				break;
			}
		}
		if (ok != 0) {
			goto out;
		}
	}
	jt.stage = 10u;
	if (j606f_hid_start != NULL) {
		j606f_hid_start();
	}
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
	    "jt=%x/%x/%d h=%d/%d/%u id=%02x%02x%02x%02x%02x%02x fw=%x/%x rs=%x crc=%x"
	    " tx=%x/%x pt=%x/%x f=%u c=%u xy=%u/%u m=%ux%u e=%u"
	    " w=%u/%x/%u/%d/%u ba=%u rb=%x rc=%08x/%08x/%08x/%08x"
	    " cb=%x/%x/%x/%x vf=%u va=%x v1=%u/%x ck=%u"
	    " l=%02x%02x%02x%02x",
	    jt.enabled, jt.stage, (int)jt.error,
	    j606f_hid_state[0], j606f_hid_state[7],
	    native_hid_input_events[6],
	    jt.ids[0][0], jt.ids[0][1], jt.ids[0][2],
	    jt.ids[0][3], jt.ids[0][4], jt.ids[0][5],
	    jt.fw_ver, jt.fw_ok, jt.reset_state0, jt.crc_flag,
	    jt.tx_copy, jt.tx_dma, jt.parts, jt.cascade,
	    jt.frames, jt.contacts, jt.px, jt.py, jt.max_x, jt.max_y,
	    jt.read_errors,
	    jt.wr_part, jt.wr_off, jt.wr_chunks, (int)jt.last_rc, jt.last_len,
	    jt.boot_attempts, jt.rdback,
	    jt.g_ilm, jt.r_ilm, jt.g_dlm, jt.r_dlm,
	    jt.cb[0], jt.cb[1], jt.cb[2], jt.cb[3],
	    jt.vm, jt.va, jt.vm1, jt.va1, jt.chunk,
	    jt.last[0], jt.last[1], jt.last[2], jt.last[3]);
}
