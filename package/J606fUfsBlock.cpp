// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Lenovo Tab P11 (TB-J606F), SM6115P: production read-only UFS block provider.
//
// The firmware (Mu-Silicium UFSDxe) leaves ufshc@4804000 enabled in HS mode
// with an idle UTRL, all bengal GCC UFS branches on and the apps SMMU in
// global bypass (CLIENTPD=1). This provider adopts that state exactly as
// validated by package/J606fUfsProbe.c phase 2 (run 52128525884):
//   - 16 KiB physically contiguous DMA buffer below 4 GiB
//   - UTRL takeover (UTRD @0, UCD @4096, RSP @UCD+512, PRDT @UCD+1024,
//     DATA @8192, up to 8192 bytes = 2 x 4096-B blocks per SCSI command)
//   - NOP OUT, Query bCurrentPowerMode, START STOP UNIT (LU 0xD0),
//     TEST UNIT READY, READ CAPACITY(10), READ(10) of LUN 0 GPT header (LBA 1)
//     and GPT entries, then publish the userdata window as an
//     IOBlockStorageDevice for the original IOStorageFamily / APFS.
//
// Writes are refused unless "j606f-ufs-write=1" is explicitly present.
// "j606f-ufs-block-probe=1" panics with a compact IOKit attach + first-block
// read summary on the framebuffer panic screen for hardware verification.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorage.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <IOKit/IOBSD.h>
#include <sys/types.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <kern/debug.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#define J606F_HC_BASE      0x04804000ULL
#define J606F_HC_SIZE      0x00003000ULL
#define J606F_BUF_BYTES    16384U
#define J606F_UCD_OFF      4096U
#define J606F_RSP_REL      512U
#define J606F_PRDT_REL     1024U
#define J606F_DATA_OFF     8192U
#define J606F_DATA_BYTES   8192U
#define J606F_BLOCK        4096U
#define J606F_MAX_CHUNK    (J606F_DATA_BYTES / J606F_BLOCK)
#define J606F_MAX_LBA      0xFFFFFFFFULL

struct j606f_ufs_status {
	uint32_t ocs;
	uint32_t response;
	uint32_t scsi;
};

static uintptr_t j606f_hc;
static uint8_t *j606f_buf;
static uint64_t j606f_phys;
static IOBufferMemoryDescriptor *j606f_dma;
static OSSharedPtr<IOMemoryMap> j606f_hc_map;
static IOLock *j606f_gate;
static uint64_t j606f_ud_first;
static uint64_t j606f_ud_last;
static uint32_t j606f_block_size;
static uint32_t j606f_win_count;
static uint64_t j606f_win_first[2];
static uint64_t j606f_win_last[2];
static char j606f_win_name[2][32];
static IOService *j606f_root_service;
static bool j606f_ready;
static bool j606f_writable;
static uint32_t j606f_read_errors;
static uint32_t j606f_write_errors;
static uint64_t j606f_io_calls;
extern "C" {
uint64_t j606f_ufs_requests;
uint64_t j606f_ufs_cmds;
uint64_t j606f_ufs_cmd_ticks;
uint64_t j606f_ufs_timeouts;
uint64_t j606f_ufs_blocks;
uint64_t j606f_ufs_bad_status;
}

static inline uint32_t
j606f_rd32(uintptr_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
j606f_wr32(uintptr_t base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
}

static uint64_t
j606f_cntpct(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static uint64_t
j606f_cntfrq(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	if (v < 1000000ULL || v > 1000000000ULL) {
		v = 19200000ULL;
	}
	return v;
}

static void
j606f_delay_ms(uint32_t ms)
{
	uint64_t start = j606f_cntpct();
	uint64_t ticks = (j606f_cntfrq() * (uint64_t)ms) / 1000ULL;
	while (j606f_cntpct() - start < ticks) {
		__asm__ volatile("yield");
	}
}

static void
j606f_clean(const void *addr, uint32_t len)
{
	uintptr_t a = (uintptr_t)addr & ~(uintptr_t)63;
	uintptr_t end = (uintptr_t)addr + len;
	for (; a < end; a += 64) {
		__asm__ volatile("dc cvac, %0" : : "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" : : : "memory");
}

static void
j606f_clean_inv(const void *addr, uint32_t len)
{
	uintptr_t a = (uintptr_t)addr & ~(uintptr_t)63;
	uintptr_t end = (uintptr_t)addr + len;
	for (; a < end; a += 64) {
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" : : : "memory");
}

static int
j606f_wait_reg(uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t start = j606f_cntpct();
	uint64_t ticks = (j606f_cntfrq() * (uint64_t)ms) / 1000ULL;
	while (j606f_cntpct() - start < ticks) {
		if ((j606f_rd32(j606f_hc, off) & mask) == want) {
			return 1;
		}
		__asm__ volatile("yield");
	}
	return 0;
}

static int
j606f_wait_dbr(uint32_t bit, uint32_t ms)
{
	uint64_t start = j606f_cntpct();
	uint64_t ticks = (j606f_cntfrq() * (uint64_t)ms) / 1000ULL;
	while (j606f_cntpct() - start < ticks) {
		if ((j606f_rd32(j606f_hc, 0x58) & bit) == 0) {
			return 1;
		}
		__asm__ volatile("yield");
	}
	return 0;
}

static void
j606f_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t
j606f_get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t
j606f_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
j606f_get_le64(const uint8_t *p)
{
	return (uint64_t)j606f_get_le32(p) | ((uint64_t)j606f_get_le32(p + 4) << 32);
}

static uint32_t
j606f_crc32(const uint8_t *data, uint32_t bytes, bool header)
{
	uint32_t crc = 0xFFFFFFFFU;
	for (uint32_t i = 0; i < bytes; i++) {
		crc ^= (header && i >= 16 && i < 20) ? 0U : data[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
		}
	}
	return ~crc;
}

static int
j606f_submit(void)
{
	j606f_clean(j606f_buf, J606F_BUF_BYTES);
	j606f_wr32(j606f_hc, 0x20, 0xFFFFFFFFU);
	j606f_wr32(j606f_hc, 0x58, 1U);
	return j606f_wait_dbr(1U, 1000);
}

static struct j606f_ufs_status
j606f_command(uint8_t lun, const uint8_t *cdb, uint32_t cdb_len,
    int to_host, uint32_t length)
{
	struct j606f_ufs_status res = { 0xF, 0xFF, 0xFF };
	uint8_t *ucd = j606f_buf + J606F_UCD_OFF;
	uint64_t ucd_phys = j606f_phys + J606F_UCD_OFF;
	uint32_t dir = length ? (to_host ? 2U : 1U) : 0U;

	/* Keep the DATA area intact for WRITE(10): j606f_io_blocks placed the
	 * payload at J606F_DATA_OFF before calling us (first 8 KiB hold the
	 * UTRD/UCD/PRDT and are cleared). */
	memset(j606f_buf, 0, (length != 0u && !to_host) ? J606F_DATA_OFF : J606F_BUF_BYTES);
	ucd[0] = 0x01;
	ucd[1] = to_host ? 0x40 : 0x00;
	ucd[2] = lun;
	ucd[3] = 0;
	j606f_put_be32(ucd + 12, length);
	for (uint32_t i = 0; i < cdb_len && i < 16; i++) {
		ucd[16 + i] = cdb[i];
	}
	j606f_wr32((uintptr_t)j606f_buf, 0, 0x10000000U | (dir << 25));
	j606f_wr32((uintptr_t)j606f_buf, 8, 0x0FU);
	j606f_wr32((uintptr_t)j606f_buf, 16, (uint32_t)ucd_phys);
	j606f_wr32((uintptr_t)j606f_buf, 20, (uint32_t)(ucd_phys >> 32));
	j606f_wr32((uintptr_t)j606f_buf, 24,
	    (512U >> 2) | ((J606F_RSP_REL >> 2) << 16));
	uint32_t prds = length ? 1U : 0U;
	j606f_wr32((uintptr_t)j606f_buf, 28,
	    prds | ((J606F_PRDT_REL >> 2) << 16));
	if (length) {
		uint64_t data_phys = j606f_phys + J606F_DATA_OFF;
		uint8_t *prd = ucd + J606F_PRDT_REL;
		j606f_wr32((uintptr_t)prd, 0, (uint32_t)data_phys);
		j606f_wr32((uintptr_t)prd, 4, (uint32_t)(data_phys >> 32));
		j606f_wr32((uintptr_t)prd, 12, length - 1U);
	}
	uint64_t cmd_start = j606f_cntpct();
	j606f_ufs_cmds++;
	if (!j606f_submit()) {
		j606f_ufs_timeouts++;
		j606f_ufs_cmd_ticks += j606f_cntpct() - cmd_start;
		j606f_clean_inv(j606f_buf, J606F_BUF_BYTES);
		return res;
	}
	j606f_ufs_cmd_ticks += j606f_cntpct() - cmd_start;
	j606f_clean_inv(j606f_buf, J606F_BUF_BYTES);
	res.ocs = *(volatile uint32_t *)(j606f_buf + 8) & 0xFFU;
	res.response = ucd[J606F_RSP_REL + 6];
	res.scsi = ucd[J606F_RSP_REL + 7];
	return res;
}

static uint32_t
j606f_query(uint32_t kind, uint8_t opcode, uint8_t idn, uint32_t *value)
{
	uint8_t *ucd = j606f_buf + J606F_UCD_OFF;
	uint64_t ucd_phys = j606f_phys + J606F_UCD_OFF;
	*value = 0;
	memset(j606f_buf, 0, J606F_DATA_OFF);
	if (kind == 0) {
		ucd[0] = 0x00;
	} else {
		ucd[0] = 0x16;
		ucd[5] = 0x01;
		ucd[12] = opcode;
		ucd[13] = idn;
	}
	ucd[3] = 1;
	j606f_wr32((uintptr_t)j606f_buf, 0, 0x10000000U);
	j606f_wr32((uintptr_t)j606f_buf, 8, 0x0FU);
	j606f_wr32((uintptr_t)j606f_buf, 16, (uint32_t)ucd_phys);
	j606f_wr32((uintptr_t)j606f_buf, 20, (uint32_t)(ucd_phys >> 32));
	j606f_wr32((uintptr_t)j606f_buf, 24,
	    (512U >> 2) | ((J606F_RSP_REL >> 2) << 16));
	j606f_wr32((uintptr_t)j606f_buf, 28, (J606F_PRDT_REL >> 2) << 16);
	if (!j606f_submit()) {
		j606f_clean_inv(j606f_buf, J606F_BUF_BYTES);
		return 0xFU;
	}
	j606f_clean_inv(j606f_buf, J606F_BUF_BYTES);
	*value = j606f_get_be32(ucd + J606F_RSP_REL + 20);
	return *(volatile uint32_t *)(j606f_buf + 8) & 0xFFU;
}

static bool
j606f_adopt(void)
{
	j606f_wr32(j606f_hc, 0x24, 0);
	j606f_wr32(j606f_hc, 0x60, 0);
	j606f_wr32(j606f_hc, 0x50, (uint32_t)j606f_phys);
	j606f_wr32(j606f_hc, 0x54, (uint32_t)(j606f_phys >> 32));
	j606f_wr32(j606f_hc, 0x20, 0xFFFFFFFFU);
	j606f_wr32(j606f_hc, 0x60, 1U);
	return j606f_wait_reg(0x30, 0x2U, 0x2U, 1000) != 0;
}

static bool
j606f_io_blocks_lun(uint8_t lun, uint64_t lba, uint32_t blocks,
    uint8_t *data, bool write)
{
	uint8_t cdb[10];
	uint32_t done = 0;

	while (done < blocks) {
		uint32_t chunk = blocks - done;
		if (chunk > J606F_MAX_CHUNK) {
			chunk = J606F_MAX_CHUNK;
		}
		uint64_t at = lba + done;
		if (at > J606F_MAX_LBA) {
			return false;
		}
		cdb[0] = write ? 0x2A : 0x28;
		cdb[1] = 0;
		cdb[2] = (uint8_t)(at >> 24);
		cdb[3] = (uint8_t)(at >> 16);
		cdb[4] = (uint8_t)(at >> 8);
		cdb[5] = (uint8_t)at;
		cdb[6] = 0;
		cdb[7] = (uint8_t)(chunk >> 8);
		cdb[8] = (uint8_t)chunk;
		cdb[9] = 0;
		uint32_t bytes = chunk * j606f_block_size;
		if (write) {
			memcpy(j606f_buf + J606F_DATA_OFF, data + done * j606f_block_size, bytes);
		}
		struct j606f_ufs_status st = j606f_command(lun, cdb, 10, !write, bytes);
		if (st.ocs != 0 || st.scsi != 0) {
			j606f_ufs_bad_status++;
			return false;
		}
		j606f_ufs_blocks += chunk;
		if (!write) {
			memcpy(data + done * j606f_block_size, j606f_buf + J606F_DATA_OFF, bytes);
		}
		done += chunk;
	}
	return true;
}

static bool
j606f_io_blocks(uint64_t lba, uint32_t blocks, uint8_t *data, bool write)
{
	return j606f_io_blocks_lun(0, lba, blocks, data, write);
}

static bool
j606f_gpt_find_lun(uint8_t lun, const char *want, uint64_t *first,
    uint64_t *last)
{
	uint8_t header[J606F_BLOCK];
	uint32_t hdr_crc, hdr_bytes, ent_count, ent_size, blocks;
	uint64_t ent_lba;
	uint32_t want_len = (uint32_t)strlen(want);

	if (!j606f_io_blocks_lun(lun, 1, 1, header, false)) {
		return false;
	}
	if (j606f_get_le32(header) != 0x20494645U ||
	    j606f_get_le32(header + 4) != 0x54524150U ||
	    j606f_get_le32(header + 8) != 0x00010000U) {
		return false;
	}
	hdr_bytes = j606f_get_le32(header + 12);
	hdr_crc = j606f_get_le32(header + 16);
	if (hdr_bytes < 92 || hdr_bytes > J606F_BLOCK ||
	    j606f_crc32(header, hdr_bytes, true) != hdr_crc) {
		return false;
	}
	ent_lba = j606f_get_le64(header + 72);
	ent_count = j606f_get_le32(header + 80);
	ent_size = j606f_get_le32(header + 84);
	if (ent_lba < 2 || ent_lba > 64 || !ent_count || ent_count > 128 ||
	    ent_size != 128) {
		return false;
	}
	blocks = (ent_count * ent_size + j606f_block_size - 1) / j606f_block_size;
	if (blocks > J606F_DATA_BYTES / j606f_block_size) {
		blocks = J606F_DATA_BYTES / j606f_block_size;
	}
	uint8_t *entries = j606f_buf + J606F_DATA_OFF;
	if (!j606f_io_blocks_lun(lun, ent_lba, blocks, entries, false)) {
		return false;
	}
	uint32_t limit = blocks * j606f_block_size;
	for (uint32_t i = 0; i < ent_count && (i + 1U) * 128U <= limit; i++) {
		const uint8_t *e = entries + i * 128U;
		bool ok = true;
		for (uint32_t c = 0; c < want_len && c < 32; c++) {
			if (e[56 + 2 * c] != (uint8_t)want[c] || e[57 + 2 * c] != 0) {
				ok = false;
				break;
			}
		}
		if (ok && (want_len >= 32 || (e[56 + 2 * want_len] == 0 && e[57 + 2 * want_len] == 0))) {
			*first = j606f_get_le64(e + 32);
			*last = j606f_get_le64(e + 40);
			return *last > *first && *last <= J606F_MAX_LBA;
		}
	}
	return false;
}

static bool
j606f_gpt_find(const char *want, uint64_t *first, uint64_t *last)
{
	return j606f_gpt_find_lun(0, want, first, last);
}

// ---------------------------------------------------------------------------
// boot slot persistence: locate the LUNs whose GPT carry "boot_a" / "boot_b"
// and stream a boot image into every found slot (the active slot is unknown
// to us: the stock ABL booted Android from the other slot after boot_a was
// written).  Used by the USB console "flash <size>" command so a new
// display_boot image is picked up on the next ordinary PSCI reset without
// going through fastboot.
static int j606f_boot_lun[2] = { -1, -1 };
static uint64_t j606f_boot_first[2];
static uint64_t j606f_boot_blocks[2];
static uint32_t j606f_boot_total;
static uint32_t j606f_boot_done;
static int j606f_boot_rc;
static int j606f_boot_slots;
static uint8_t j606f_boot_head[J606F_BLOCK];
static uint8_t j606f_boot_rd[J606F_BLOCK];
static int j606f_boot_verify;

static int
j606f_boot_find_slot(const char *name, int slot)
{
	uint64_t first = 0, last = 0;

	j606f_boot_lun[slot] = -1;
	for (uint8_t lun = 0; lun < 8u; lun++) {
		if (j606f_gpt_find_lun(lun, name, &first, &last)) {
			j606f_boot_lun[slot] = lun;
			j606f_boot_first[slot] = first;
			j606f_boot_blocks[slot] = last - first + 1ULL;
			return 0;
		}
	}
	return -1;
}

extern "C" int
j606f_ufs_boot_locate(void)
{
	int found = 0;

	if (!j606f_ready || !j606f_gate) {
		j606f_boot_rc = -1;
		return -1;
	}
	IOLockLock(j606f_gate);
	if (j606f_boot_find_slot("boot_a", 0) == 0) {
		found++;
	}
	if (j606f_boot_find_slot("boot_b", 1) == 0) {
		found++;
	}
	IOLockUnlock(j606f_gate);
	j606f_boot_slots = found;
	if (found == 0) {
		j606f_boot_rc = -2;
		return -2;
	}
	j606f_boot_rc = 0;
	return 0;
}

extern "C" int
j606f_ufs_boot_begin(uint32_t total)
{
	uint64_t need;

	j606f_boot_total = total;
	j606f_boot_done = 0;
	j606f_boot_rc = 0;
	if (j606f_boot_slots == 0) {
		int rc = j606f_ufs_boot_locate();
		if (rc != 0) {
			return rc;
		}
	}
	need = (total + J606F_BLOCK - 1u) / J606F_BLOCK;
	for (int i = 0; i < 2; i++) {
		if (j606f_boot_lun[i] >= 0 &&
		    need > j606f_boot_blocks[i]) {
			j606f_boot_rc = -3;
			return -3;
		}
	}
	return 0;
}

extern "C" int
j606f_ufs_boot_write(uint32_t offset, const void *data, uint32_t len)
{
	uint64_t block;
	uint32_t count;
	bool ok = true;

	if (!j606f_ready || !j606f_gate || j606f_boot_slots == 0) {
		j606f_boot_rc = -1;
		return -1;
	}
	if ((offset % J606F_BLOCK) != 0u || (len % J606F_BLOCK) != 0u ||
	    len == 0u || offset > j606f_boot_total ||
	    len > j606f_boot_total - offset) {
		j606f_boot_rc = -2;
		return -2;
	}
	block = offset / J606F_BLOCK;
	count = len / J606F_BLOCK;
	if (offset == 0u) {
		memcpy(j606f_boot_head, data, J606F_BLOCK);
	}
	IOLockLock(j606f_gate);
	for (int i = 0; i < 2 && ok; i++) {
		if (j606f_boot_lun[i] < 0) {
			continue;
		}
		ok = j606f_io_blocks_lun((uint8_t)j606f_boot_lun[i],
		    j606f_boot_first[i] + block, count,
		    (uint8_t *)data, true);
	}
	IOLockUnlock(j606f_gate);
	if (!ok) {
		j606f_boot_rc = -5;
		return -5;
	}
	j606f_boot_done = offset + len;
	return 0;
}

extern "C" int
j606f_ufs_boot_end(uint32_t total)
{
	uint8_t sc_cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

	if (!j606f_ready || !j606f_gate || j606f_boot_slots == 0) {
		j606f_boot_rc = -1;
		return -1;
	}
	(void)total;
	j606f_boot_verify = 1;
	IOLockLock(j606f_gate);
	for (int i = 0; i < 2; i++) {
		if (j606f_boot_lun[i] >= 0) {
			(void)j606f_command((uint8_t)j606f_boot_lun[i],
			    sc_cdb, 10, 0, 0);
		}
	}
	/* Read the first block back from every slot and compare it with the
	 * block that was written: tells us whether the write really reached
	 * the flash (ABL kept booting Android after the previous flash, so
	 * the write path itself is the suspect). */
	for (int i = 0; i < 2; i++) {
		if (j606f_boot_lun[i] < 0) {
			continue;
		}
		memset(j606f_boot_rd, 0, J606F_BLOCK);
		if (!j606f_io_blocks_lun((uint8_t)j606f_boot_lun[i],
		    j606f_boot_first[i], 1, j606f_boot_rd, false) ||
		    memcmp(j606f_boot_rd, j606f_boot_head, J606F_BLOCK) != 0) {
			j606f_boot_verify = 0;
		}
	}
	IOLockUnlock(j606f_gate);
	if (!j606f_boot_verify) {
		j606f_boot_rc = -6;
		return -6;
	}
	return 0;
}

extern "C" int
j606f_ufs_boot_diag(char *out, unsigned cap)
{
	if (out == nullptr || cap == 0) {
		return -1;
	}
	snprintf(out, cap,
	    "a=%d/%llu/%llu b=%d/%llu/%llu t=%u d=%u rc=%d v=%d h=%02x%02x%02x%02x",
	    j606f_boot_lun[0], (unsigned long long)j606f_boot_first[0],
	    (unsigned long long)j606f_boot_blocks[0],
	    j606f_boot_lun[1], (unsigned long long)j606f_boot_first[1],
	    (unsigned long long)j606f_boot_blocks[1],
	    j606f_boot_total, j606f_boot_done, j606f_boot_rc,
	    j606f_boot_verify, j606f_boot_rd[0], j606f_boot_rd[1],
	    j606f_boot_rd[2], j606f_boot_rd[3]);
	return 0;
}

static bool
j606f_discover_userdata(uint64_t *first, uint64_t *last)
{
	static const char *const names[] = { "unixnu-os", "userdata" };
	for (unsigned name_index = 0; name_index < 2; name_index++) {
		if (j606f_gpt_find(names[name_index], first, last)) {
			return true;
		}
	}
	return false;
}

// Ask the stock ABL for fastboot on the next reset: write the Android BCB
// command "bootonce-bootloader" into the first 32 bytes of the "misc" GPT
// partition. This is what Android's reboot-bootloader leaves behind; the IMEM
// restart-reason cookie (0x77665500) is not honoured by this ABL. The rest of
// the misc block is preserved. Requires j606f-ufs-write=1 for the published
// block device; direct calls from the USB console use the same flag.
static uint8_t j606f_bcb_block[J606F_BLOCK];

extern "C" int
j606f_ufs_reboot_fastboot(char *out, unsigned cap)
{
	static const char cmd[] = "bootonce-bootloader";
	uint64_t first = 0, last = 0;
	int rc = 0;

	if (out != nullptr && cap != 0) {
		out[0] = 0;
	}
	if (!j606f_ready || !j606f_gate) {
		return -1;
	}
	if (!j606f_writable) {
		return -2;
	}
	IOLockLock(j606f_gate);
	if (!j606f_gpt_find("misc", &first, &last)) {
		rc = -3;
		goto done;
	}
	if (!j606f_io_blocks(first, 1, j606f_bcb_block, false)) {
		rc = -4;
		goto done;
	}
	memset(j606f_bcb_block, 0, 32);
	memcpy(j606f_bcb_block, cmd, sizeof(cmd) - 1);
	if (!j606f_io_blocks(first, 1, j606f_bcb_block, true)) {
		rc = -5;
		goto done;
	}
	/* Flush the UFS write cache so the command survives the immediate
	 * PSCI reset (SYNCHRONIZE CACHE(10)). */
	{
		uint8_t sc_cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		(void)j606f_command(0, sc_cdb, 10, 0, 0);
	}
	if (!j606f_io_blocks(first, 1, j606f_bcb_block, false)) {
		rc = -6;
		goto done;
	}
	if (memcmp(j606f_bcb_block, cmd, sizeof(cmd) - 1) != 0) {
		rc = -7;
	}
done:
	if (out != nullptr && cap != 0) {
		snprintf(out, cap, "misc=%llu rc=%d", (unsigned long long)first, rc);
	}
	IOLockUnlock(j606f_gate);
	return rc;
}

// Parse the SHNGROOT manifest written by `unixnu build userdata` at LBA 0 of
// the dedicated "unixnu-os" GPT partition. Its OS / SystemOS windows are raw
// disk images containing APFS containers; publishing each window as its own
// IOBlockStorageDevice lets the original IOStorageFamily and APFS mount root.
static bool
j606f_parse_shngroot(uint64_t part_first)
{
	uint8_t manifest[J606F_BLOCK];
	if (!j606f_io_blocks(part_first, 1, manifest, false)) {
		return false;
	}
	if (memcmp(manifest, "SHNGROOT", 8) != 0 ||
	    j606f_get_le32(manifest + 8) != 1 ||
	    j606f_get_le32(manifest + 12) < 2) {
		return false;
	}
	uint32_t count = j606f_get_le32(manifest + 12);
	if (count > 4) {
		count = 4;
	}
	j606f_win_count = 0;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = manifest + 24 + 128U * i;
		uint32_t name_len = 0;
		while (name_len < 31 && e[name_len] != 0) {
			j606f_win_name[j606f_win_count][name_len] = (char)e[name_len];
			name_len++;
		}
		j606f_win_name[j606f_win_count][name_len] = 0;
		bool is_os = memcmp(j606f_win_name[j606f_win_count], "OS", 3) == 0;
		bool is_sys = memcmp(j606f_win_name[j606f_win_count], "SystemOS", 9) == 0;
		uint64_t offset = j606f_get_le64(e + 32);
		uint64_t size = j606f_get_le64(e + 40);
		uint32_t block = j606f_get_le32(e + 48);
		uint32_t flags = j606f_get_le32(e + 52);
		if ((is_os || is_sys) && j606f_win_count < 2 &&
		    block == 512 && (flags & 1U) != 0 &&
		    (offset % J606F_BLOCK) == 0 && (size % 512ULL) == 0 &&
		    size > 0 && offset + size <=
		    (j606f_ud_last - j606f_ud_first + 1ULL) * (uint64_t)J606F_BLOCK &&
		    part_first + offset / J606F_BLOCK <= J606F_MAX_LBA) {
			uint64_t first = part_first + offset / J606F_BLOCK;
			uint64_t blocks = (size + J606F_BLOCK - 1ULL) / J606F_BLOCK;
			uint64_t last = first + blocks - 1ULL;
			if (last <= J606F_MAX_LBA) {
				j606f_win_first[j606f_win_count] = first;
				j606f_win_last[j606f_win_count] = last;
				j606f_win_count++;
			}
		}
	}
	return j606f_win_count > 0;
}

// Mirror the proven ShengUfs window properties: internal virtual interconnect
// so Disk Arbitration mounts these windows during boot, and solid-state medium
// characteristics so XNU does not treat the root disk as rotating.
static void
j606f_set_internal_properties(IOService *service)
{
	OSDictionary *protocol = OSDictionary::withCapacity(2);
	OSString *location = OSString::withCString(kIOPropertyInternalKey);
	OSString *interconnect = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
	if (protocol && location && interconnect &&
	    protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location) &&
	    protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, interconnect)) {
		service->setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
	}
	OSSafeReleaseNULL(interconnect);
	OSSafeReleaseNULL(location);
	OSSafeReleaseNULL(protocol);
	OSDictionary *characteristics = OSDictionary::withCapacity(1);
	OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
	if (characteristics && medium &&
	    characteristics->setObject(kIOPropertyMediumTypeKey, medium)) {
		service->setProperty(kIOPropertyDeviceCharacteristicsKey, characteristics);
	}
	OSSafeReleaseNULL(medium);
	OSSafeReleaseNULL(characteristics);
}

static bool
j606f_media_uuid_exists(const char *uuid)
{
	OSDictionary *matching = IOService::serviceMatching("IOMedia");
	OSDictionary *properties = OSDictionary::withCapacity(1);
	OSString *wanted = OSString::withCString(uuid);
	bool found = false;
	if (matching && properties && wanted &&
	    properties->setObject("UUID", wanted) &&
	    matching->setObject("IOPropertyMatch", properties)) {
		OSIterator *iterator = IOService::getMatchingServices(matching);
		if (iterator) {
			found = iterator->getNextObject() != nullptr;
			iterator->release();
		}
	}
	OSSafeReleaseNULL(wanted);
	OSSafeReleaseNULL(properties);
	OSSafeReleaseNULL(matching);
	return found;
}

extern "C" void j606f_usb_start(void) __attribute__((weak_import));

class J606fUfsBlock : public IOBlockStorageDevice {
	OSDeclareDefaultStructors(J606fUfsBlock)
	uint64_t fBaseLba;
	uint64_t fBlockCount;
	bool fWindow;
	bool f512Emulation;
public:
	bool initWindow(const char *name, uint64_t first, uint64_t last);
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;

	IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block,
	    UInt64 nblks, IOStorageAttributes *attributes,
	    IOStorageCompletion *completion) override;
	IOReturn doEjectMedia() override;
	IOReturn doFormatMedia(UInt64 byteCapacity) override;
	UInt32 doGetFormatCapacities(UInt64 *capacities,
	    UInt32 capacitiesMaxCount) const override;
	char *getVendorString() override;
	char *getProductString() override;
	char *getRevisionString() override;
	char *getAdditionalDeviceInfoString() override;
	IOReturn reportBlockSize(UInt64 *blockSize) override;
	IOReturn reportEjectability(bool *isEjectable) override;
	IOReturn reportMaxValidBlock(UInt64 *maxBlock) override;
	IOReturn reportMediaState(bool *mediaPresent, bool *changedState) override;
	IOReturn reportRemovability(bool *isRemovable) override;
	IOReturn reportWriteProtection(bool *isWriteProtected) override;
	IOReturn doSynchronizeCache() override;
	IOReturn getWriteCacheState(bool *enabled) override;
	IOReturn setWriteCacheState(bool enabled) override;
	IOReturn doUnmap(IOBlockStorageDeviceExtent *extents,
	    UInt32 extentsCount, IOStorageUnmapOptions options) override;
	IOReturn doSynchronize(UInt64 block, UInt64 nblks,
	    IOStorageSynchronizeOptions options) override;
	IOReturn doGetProvisionStatus(UInt64 block, UInt64 nblks,
	    UInt32 *extentsCount, IOBlockStorageProvisionDeviceExtent *extents,
	    IOStorageGetProvisionStatusOptions options) override;
};

OSDefineMetaClassAndStructors(J606fUfsBlock, IOBlockStorageDevice)

extern "C" {
extern volatile int native_owner_cache_stage;
extern volatile int native_owner_cache_mount_status;
extern volatile int native_owner_cache_status;
extern volatile int native_owner_cache_authorized;
extern volatile int native_owner_cache_native_union;
}

static void
j606f_watch_thread(void *, wait_result_t)
{
	IOSleep(25000);
	panic("J606F sysos watch stage=%d mount=%d status=%d auth=%d union=%d "
	    "calls=%llu rerr=%u werr=%u",
	    native_owner_cache_stage, native_owner_cache_mount_status,
	    native_owner_cache_status, native_owner_cache_authorized,
	    native_owner_cache_native_union,
	    (unsigned long long)j606f_io_calls, j606f_read_errors, j606f_write_errors);
}

// Publish SystemOS first, then OS, waiting for each APFS volume's IOMedia UUID
// before exposing the next window (same ordering as the gta4l/ShengUfs root
// publisher). UUIDs are the signed APFS volume UUIDs of the pinned 21H461
// OS/SystemOS disk images.
static void
j606f_publish_thread(void *, wait_result_t)
{
	const char *const names[2] = { "SystemOS", "OS" };
	const char *const uuids[2] = {
		"8846FE78-2910-4297-AF97-D59BB6F8FC16",
		"04769D26-2CA0-4825-B443-E2E5F88300F2",
	};
	for (unsigned pass = 0; pass < 2; pass++) {
		int index = -1;
		for (uint32_t i = 0; i < j606f_win_count; i++) {
			if (!strcmp(j606f_win_name[i], names[pass])) {
				index = (int)i;
				break;
			}
		}
		if (index < 0) {
			panic("J606F-UFS block: missing %s window", names[pass]);
		}
		J606fUfsBlock *child = new J606fUfsBlock;
		if (!child ||
		    !child->initWindow(j606f_win_name[index],
		        j606f_win_first[index], j606f_win_last[index]) ||
		    !child->attach(j606f_root_service) ||
		    !child->start(j606f_root_service)) {
			panic("J606F-UFS block: window %s attach failed", names[pass]);
		}
		for (unsigned tick = 0; tick < 300; tick++) {
			if (j606f_media_uuid_exists(uuids[pass])) {
				break;
			}
			IOSleep(100);
		}
		if (!j606f_media_uuid_exists(uuids[pass])) {
			panic("J606F-UFS block: %s media UUID %s not ready",
			    names[pass], uuids[pass]);
		}
	}
	if (j606f_root_service) {
		j606f_root_service->release();
		j606f_root_service = nullptr;
	}
}

bool
J606fUfsBlock::initWindow(const char *name, uint64_t first, uint64_t last)
{
	if (!init(nullptr) || last <= first) {
		return false;
	}
	fBaseLba = first;
	fBlockCount = last - first + 1ULL;
	fWindow = true;
	f512Emulation = true;
	setName(name);
	return true;
}

IOService *
J606fUfsBlock::probe(IOService *provider, SInt32 *score)
{
	if (!OSDynamicCast(IOPlatformExpertDevice, provider)) {
		return nullptr;
	}
	if (score) {
		*score = 500;
	}
	return this;
}

bool
J606fUfsBlock::start(IOService *provider)
{
	int diag = 0, writable = 0, native_root = 0;
	PE_parse_boot_argn("j606f-ufs-block-probe", &diag, sizeof(diag));
	PE_parse_boot_argn("j606f-ufs-write", &writable, sizeof(writable));
	PE_parse_boot_argn("native-ufs-root", &native_root, sizeof(native_root));
	j606f_writable = (writable == 1);

	if (fWindow) {
		if (!j606f_ready || !IOBlockStorageDevice::start(provider)) {
			return false;
		}
		setProperty(kIOMaximumBlockCountReadKey,
		    (unsigned long long)(J606F_MAX_CHUNK * (J606F_BLOCK / 512U)), 32);
		setProperty(kIOMaximumByteCountReadKey,
		    (unsigned long long)(J606F_MAX_CHUNK * J606F_BLOCK), 32);
		setProperty(kIOMaximumSegmentCountReadKey, (unsigned long long)1, 32);
		j606f_set_internal_properties(this);
		registerService();
		return true;
	}
	if (!j606f_gate) {
		j606f_gate = IOLockAlloc();
	}
	if (!j606f_gate) {
		panic("J606F-UFS block: lock allocation failed");
	}
	if (!j606f_ready) {
		IODeviceMemory *mem = IODeviceMemory::withRange(J606F_HC_BASE, J606F_HC_SIZE);
		if (mem) {
			j606f_hc_map = OSSharedPtr<IOMemoryMap>(
			    mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
			mem->release();
		}
		j606f_hc = j606f_hc_map ? (uintptr_t)j606f_hc_map->getVirtualAddress() : 0;
		if (!j606f_hc) {
			panic("J606F-UFS block: MMIO map failed");
		}
		j606f_dma = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    static_cast<IOOptionBits>(kIODirectionInOut) |
		    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
		    static_cast<IOOptionBits>(kIOMemoryMapperNone),
		    J606F_BUF_BYTES, PAGE_SIZE);
		if (!j606f_dma) {
			panic("J606F-UFS block: DMA allocation failed");
		}
		IOByteCount contiguous = 0;
		j606f_buf = (uint8_t *)j606f_dma->getBytesNoCopy();
		j606f_phys = j606f_dma->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
		if (!j606f_buf || !j606f_phys || (j606f_phys & 0xFFFULL) != 0 ||
		    (j606f_phys >> 32) != 0 || contiguous < J606F_BUF_BYTES) {
			panic("J606F-UFS block: bad DMA phys=%llx len=%llu",
			    (unsigned long long)j606f_phys, (unsigned long long)contiguous);
		}
		memset(j606f_buf, 0, J606F_BUF_BYTES);
		j606f_clean_inv(j606f_buf, J606F_BUF_BYTES);
		if (!j606f_adopt()) {
			panic("J606F-UFS block: adopt failed hcs=%08x", j606f_rd32(j606f_hc, 0x30));
		}
		uint32_t power = 0;
		j606f_query(0, 0, 0, &power);
		j606f_query(1, 0x03, 0x02, &power);
		uint8_t ssu_cdb[6] = { 0x1B, 0, 0, 0, 0x10, 0 };
		(void)j606f_command(0xD0, ssu_cdb, 6, 0, 0);
		j606f_delay_ms(80);
		uint8_t tur_cdb[6] = { 0, 0, 0, 0, 0, 0 };
		struct j606f_ufs_status tur = { 0xF, 0xFF, 0xFF };
		for (unsigned i = 0; i < 3; i++) {
			tur = j606f_command(0, tur_cdb, 6, 0, 0);
			if (tur.ocs == 0 && tur.scsi == 0) {
				break;
			}
			j606f_delay_ms(20);
		}
		if (tur.ocs != 0 || tur.scsi != 0) {
			panic("J606F-UFS block: TUR failed %x/%02x/%02x", tur.ocs, tur.response, tur.scsi);
		}
		uint8_t cap_cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		struct j606f_ufs_status rc = j606f_command(0, cap_cdb, 10, 1, 8);
		uint32_t last_lba = j606f_get_be32(j606f_buf + J606F_DATA_OFF);
		j606f_block_size = j606f_get_be32(j606f_buf + J606F_DATA_OFF + 4);
		if (rc.ocs != 0 || rc.scsi != 0 || j606f_block_size != J606F_BLOCK) {
			panic("J606F-UFS block: capacity failed %x/%02x/%02x last=%08x blk=%08x",
			    rc.ocs, rc.response, rc.scsi, last_lba, j606f_block_size);
		}
		if (!j606f_discover_userdata(&j606f_ud_first, &j606f_ud_last) ||
		    j606f_ud_last > (uint64_t)last_lba) {
			panic("J606F-UFS block: GPT partition not found last=%08x", last_lba);
		}
		j606f_ready = true;
	}
	fBaseLba = j606f_ud_first;
	fBlockCount = j606f_ud_last - j606f_ud_first + 1ULL;
	fWindow = false;
	f512Emulation = false;
	if (!IOBlockStorageDevice::start(provider)) {
		return false;
	}
	setProperty(kIOMaximumBlockCountReadKey, (unsigned long long)J606F_MAX_CHUNK, 32);
	setProperty(kIOMaximumByteCountReadKey,
	    (unsigned long long)(J606F_MAX_CHUNK * J606F_BLOCK), 32);
	setProperty(kIOMaximumSegmentCountReadKey, (unsigned long long)1, 32);
	uint32_t windows = 0;
	if (native_root && j606f_parse_shngroot(j606f_ud_first)) {
		windows = j606f_win_count;
		j606f_root_service = this;
		retain();
		thread_t thread = nullptr;
		int sysos_watch = 0;
		PE_parse_boot_argn("j606f-sysos-watch", &sysos_watch, sizeof(sysos_watch));
		if (sysos_watch == 1) {
			thread_t wt = nullptr;
			if (kernel_thread_start(j606f_watch_thread, nullptr, &wt) == KERN_SUCCESS) {
				thread_deallocate(wt);
			}
		}
		if (kernel_thread_start(j606f_publish_thread, nullptr, &thread) != KERN_SUCCESS) {
			release();
			j606f_root_service = nullptr;
			panic("J606F-UFS block: publisher thread failed");
		}
		thread_deallocate(thread);
	} else {
		j606f_set_internal_properties(this);
		registerService();
	}
	if (j606f_usb_start) {
		j606f_usb_start();
	}
	if (diag) {
		uint8_t probe[J606F_BLOCK];
		bool ok = j606f_io_blocks(j606f_ud_first, 1, probe, false);
		panic("J606F-UFS block ready (read-only)\n"
		    "hcs=%08x dbr=%08x rsr=%08x phys=%08x:%08x\n"
		    "part=%llx..%llx blk=%08x ro=%x win=%x\n"
		    "first=%08x:%08x:%08x:%08x",
		    j606f_rd32(j606f_hc, 0x30), j606f_rd32(j606f_hc, 0x58),
		    j606f_rd32(j606f_hc, 0x60),
		    (uint32_t)j606f_phys, (uint32_t)(j606f_phys >> 32),
		    (unsigned long long)j606f_ud_first,
		    (unsigned long long)j606f_ud_last,
		    j606f_block_size, j606f_writable ? 0U : 1U, windows,
		    ok ? j606f_get_le32(probe) : 0xFFFFFFFFU,
		    ok ? j606f_get_le32(probe + 4) : 0xFFFFFFFFU,
		    ok ? j606f_get_le32(probe + 8) : 0xFFFFFFFFU,
		    ok ? j606f_get_le32(probe + 12) : 0xFFFFFFFFU);
	}
	return true;
}

void
J606fUfsBlock::stop(IOService *provider)
{
	if (!fWindow) {
		j606f_ready = false;
	}
	IOBlockStorageDevice::stop(provider);
}

void
J606fUfsBlock::free()
{
	if (!fWindow && j606f_dma) {
		j606f_dma->release();
		j606f_dma = nullptr;
	}
	if (!fWindow) {
		j606f_buf = nullptr;
	}
	if (!fWindow) {
		j606f_hc_map = OSSharedPtr<IOMemoryMap>();
		j606f_hc = 0;
	}
	if (!fWindow && j606f_gate) {
		IOLockFree(j606f_gate);
		j606f_gate = nullptr;
	}
	IOBlockStorageDevice::free();
}

IOReturn
J606fUfsBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block,
    UInt64 nblks, IOStorageAttributes *attributes,
    IOStorageCompletion *completion)
{
	(void)attributes;
	if (!buffer || !completion || !completion->action || nblks == 0) {
		return kIOReturnBadArgument;
	}
	bool write = (buffer->getDirection() == kIODirectionOut);
	if (write && !j606f_writable) {
		return kIOReturnNotWritable;
	}
	const UInt64 logical = f512Emulation ? 512ULL : (UInt64)j606f_block_size;
	const UInt64 capacity = f512Emulation ? (fBlockCount * (j606f_block_size / 512ULL)) : fBlockCount;
	if (!j606f_ready || block >= capacity || nblks > capacity - block ||
	    (UInt64)buffer->getLength() < nblks * logical) {
		return kIOReturnBadArgument;
	}
	uint8_t *bounce = (uint8_t *)IOMallocAligned(J606F_DATA_BYTES + J606F_BLOCK, PAGE_SIZE);
	if (!bounce) {
		return kIOReturnNoMemory;
	}
	uint8_t *full = bounce + J606F_BLOCK;
	IOReturn status = kIOReturnSuccess;
	UInt64 done = 0;
	IOLockLock(j606f_gate);
	j606f_io_calls++;
	j606f_ufs_requests++;
	if (!f512Emulation) {
		UInt64 abs = fBaseLba + block;
		while (done < nblks && status == kIOReturnSuccess) {
			UInt64 chunk = nblks - done;
			if (chunk > J606F_MAX_CHUNK) {
				chunk = J606F_MAX_CHUNK;
			}
			if (write) {
				buffer->readBytes(done * logical, full, chunk * logical);
				if (!j606f_io_blocks(abs + done, (uint32_t)chunk, full, true)) {
					j606f_write_errors++;
					status = kIOReturnIOError;
					break;
				}
			} else {
				if (!j606f_io_blocks(abs + done, (uint32_t)chunk, full, false)) {
					j606f_read_errors++;
					status = kIOReturnIOError;
					break;
				}
				buffer->writeBytes(done * logical, full, chunk * logical);
			}
			done += chunk;
		}
	} else {
		// Read contiguous 4 KiB hardware blocks in batches (up to 8 KiB per
		// READ(10)), then slice 512-byte logical sectors from the bounce buffer.
		// One hardware read per 8 logical sectors avoids 8x read amplification
		// during the multi-gigabyte SystemOS / dyld shared cache mount.
		UInt64 totalBytes = nblks * logical;
		while (done < totalBytes && status == kIOReturnSuccess) {
			UInt64 relByte = block * logical + done;
			UInt64 hwLba = fBaseLba + relByte / j606f_block_size;
			UInt32 off = (uint32_t)(relByte % j606f_block_size);
			UInt32 want = (uint32_t)((totalBytes - done < J606F_DATA_BYTES - off)
			    ? (totalBytes - done) : (J606F_DATA_BYTES - off));
			UInt32 hwBlocks = (off + want + j606f_block_size - 1U) / j606f_block_size;
			if (hwBlocks > J606F_MAX_CHUNK) {
				hwBlocks = J606F_MAX_CHUNK;
			}
			UInt32 hwBytes = hwBlocks * j606f_block_size;
			if (want > hwBytes - off) {
				want = hwBytes - off;
			}
			if (write) {
				if (off != 0 || want != hwBytes) {
					if (!j606f_io_blocks(hwLba, hwBlocks, full, false)) {
						j606f_write_errors++;
						status = kIOReturnIOError;
						break;
					}
				}
				buffer->readBytes(done, full + off, want);
				if (!j606f_io_blocks(hwLba, hwBlocks, full, true)) {
					j606f_write_errors++;
					status = kIOReturnIOError;
					break;
				}
			} else {
				if (!j606f_io_blocks(hwLba, hwBlocks, full, false)) {
					j606f_read_errors++;
					status = kIOReturnIOError;
					break;
				}
				buffer->writeBytes(done, full + off, want);
			}
			done += want;
		}
	}
	IOLockUnlock(j606f_gate);
	IOFreeAligned(bounce, J606F_DATA_BYTES + J606F_BLOCK);
	completion->action(completion->target, completion->parameter,
	    status, done);
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::doEjectMedia() { return kIOReturnUnsupported; }
IOReturn J606fUfsBlock::doFormatMedia(UInt64 byteCapacity)
{
	(void)byteCapacity;
	return kIOReturnUnsupported;
}

UInt32
J606fUfsBlock::doGetFormatCapacities(UInt64 *capacities,
    UInt32 capacitiesMaxCount) const
{
	if (!capacities || capacitiesMaxCount < 1) {
		return 0;
	}
	capacities[0] = fBlockCount * (f512Emulation ? 512ULL : (UInt64)j606f_block_size);
	return 1;
}

char *J606fUfsBlock::getVendorString() { return (char *)"Lenovo"; }
char *J606fUfsBlock::getProductString() { return (char *)"TB-J606F UFS"; }
char *J606fUfsBlock::getRevisionString() { return (char *)"1.0"; }
char *J606fUfsBlock::getAdditionalDeviceInfoString()
{
	return (char *)"SM6115 UFS userdata";
}

IOReturn J606fUfsBlock::reportBlockSize(UInt64 *blockSize)
{
	if (!blockSize) return kIOReturnBadArgument;
	*blockSize = f512Emulation ? 512ULL : (UInt64)j606f_block_size;
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::reportEjectability(bool *isEjectable)
{
	if (!isEjectable) return kIOReturnBadArgument;
	*isEjectable = false;
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::reportMaxValidBlock(UInt64 *maxBlock)
{
	if (!maxBlock) return kIOReturnBadArgument;
	*maxBlock = (fBlockCount * (f512Emulation ? (j606f_block_size / 512U) : 1U)) - 1ULL;
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::reportMediaState(bool *mediaPresent, bool *changedState)
{
	if (!mediaPresent) return kIOReturnBadArgument;
	*mediaPresent = j606f_ready;
	if (changedState) *changedState = false;
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::reportRemovability(bool *isRemovable)
{
	if (!isRemovable) return kIOReturnBadArgument;
	*isRemovable = false;
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::reportWriteProtection(bool *isWriteProtected)
{
	if (!isWriteProtected) return kIOReturnBadArgument;
	*isWriteProtected = !j606f_writable;
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::doSynchronizeCache()
{
	return j606f_ready ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn J606fUfsBlock::getWriteCacheState(bool *enabled)
{
	if (!enabled) return kIOReturnBadArgument;
	*enabled = false;
	return kIOReturnSuccess;
}

IOReturn J606fUfsBlock::setWriteCacheState(bool enabled)
{
	(void)enabled;
	return kIOReturnUnsupported;
}

IOReturn J606fUfsBlock::doUnmap(IOBlockStorageDeviceExtent *extents,
    UInt32 extentsCount, IOStorageUnmapOptions options)
{
	(void)extents; (void)extentsCount; (void)options;
	return kIOReturnUnsupported;
}

IOReturn J606fUfsBlock::doSynchronize(UInt64 block, UInt64 nblks,
    IOStorageSynchronizeOptions options)
{
	(void)block; (void)nblks; (void)options;
	return doSynchronizeCache();
}

IOReturn J606fUfsBlock::doGetProvisionStatus(UInt64 block, UInt64 nblks,
    UInt32 *extentsCount, IOBlockStorageProvisionDeviceExtent *extents,
    IOStorageGetProvisionStatusOptions options)
{
	(void)block; (void)nblks; (void)extentsCount; (void)extents; (void)options;
	return kIOReturnUnsupported;
}

// Owner SystemOS composition (offline-owner-systemos-mount.patch): the iPadOS
// dyld shared cache lives in the SystemOS cryptex. Resolve the OS and SystemOS
// APFS volume IOMedia BSD device nodes and authorize only our own read-only UFS
// windows. Both UUIDs are the pinned 21H461 IPSW volume UUIDs.
extern "C" {
static const char j606f_os_vol_uuid[] = "04769D26-2CA0-4825-B443-E2E5F88300F2";
static const char j606f_sys_vol_uuid[] = "8846FE78-2910-4297-AF97-D59BB6F8FC16";

static bool
j606f_media_by_uuid(const char *uuid, dev_t *out_dev, char *out_path, size_t out_size)
{
	if (!uuid || strlen(uuid) != 36) {
		return false;
	}
	OSDictionary *matching = IOService::serviceMatching("IOMedia");
	OSDictionary *properties = OSDictionary::withCapacity(1);
	OSString *wanted = OSString::withCString(uuid);
	bool found = false;
	if (matching && properties && wanted &&
	    properties->setObject("UUID", wanted) &&
	    matching->setObject("IOPropertyMatch", properties)) {
		OSIterator *iterator = IOService::getMatchingServices(matching);
		if (iterator) {
			while (IOService *media = OSDynamicCast(IOService, iterator->getNextObject())) {
				OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
				OSNumber *majorNumber = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
				OSNumber *minorNumber = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
				if (name && majorNumber && minorNumber && name->getLength() &&
				    (!out_path || name->getLength() < out_size - 6) &&
				    majorNumber->unsigned32BitValue() <= 255U &&
				    minorNumber->unsigned32BitValue() <= 0xFFFFFFU) {
					if (out_dev) {
						*out_dev = makedev(majorNumber->unsigned32BitValue(),
						    minorNumber->unsigned32BitValue());
					}
					if (out_path) {
						snprintf(out_path, out_size, "/dev/%s", name->getCStringNoCopy());
					}
					found = true;
					break;
				}
			}
			iterator->release();
		}
	}
	OSSafeReleaseNULL(wanted);
	OSSafeReleaseNULL(properties);
	OSSafeReleaseNULL(matching);
	return found;
}

int
native_verified_block_root_authorized(dev_t device)
{
	dev_t os_dev = (dev_t)-1, sys_dev = (dev_t)-1;
	bool os_ok = j606f_media_by_uuid(j606f_os_vol_uuid, &os_dev, nullptr, 0);
	bool sys_ok = j606f_media_by_uuid(j606f_sys_vol_uuid, &sys_dev, nullptr, 0);
	int ok = (j606f_ready && !j606f_writable && os_ok &&
	    (device == os_dev || (sys_ok && device == sys_dev))) ? 1 : 0;
	return ok;
}

int
native_verified_block_volume_device(const char *uuid, dev_t *device,
    char *path, size_t size)
{
	if (!j606f_ready || !uuid || !device || !path || size < 8) {
		return 0;
	}
	if (strcmp(uuid, j606f_sys_vol_uuid) && strcmp(uuid, j606f_os_vol_uuid)) {
		return 0;
	}
	if (!j606f_media_by_uuid(uuid, device, path, size)) {
		return 0;
	}
	return native_verified_block_root_authorized(*device);
}

// Offline owner boot manifest (offline-owner-boot-manifest.patch) asks each
// verified block provider for a stable 48-byte identity per read-only volume.
// These are development-only placeholders, SHA-384 over
// "J606fBringup.Volume.v1\0" followed by the volume UUID; they are not Apple
// or owner signatures and authenticate nothing. The kernel composes the
// /chosen/boot-manifest-hash from them so launchd's mount phase can proceed.
static const uint8_t j606f_os_manifest_digest[48] = {
	0xad, 0x1a, 0x15, 0x31, 0xcc, 0x73, 0x30, 0xe5,
	0x35, 0x1a, 0x5d, 0x7c, 0xc4, 0x6d, 0xbf, 0xbb,
	0xa3, 0xed, 0xf6, 0xb2, 0xbd, 0x2d, 0xb2, 0xc0,
	0xd0, 0x8a, 0x8d, 0xf4, 0x34, 0x31, 0xdc, 0xe1,
	0x86, 0xf5, 0xd1, 0xd2, 0xbf, 0xaa, 0xad, 0x31,
	0xee, 0x01, 0xc6, 0x5f, 0xad, 0xfb, 0x49, 0x37
};
static const uint8_t j606f_sys_manifest_digest[48] = {
	0xb9, 0xec, 0x2e, 0xa3, 0xcf, 0x79, 0x28, 0x48,
	0x8e, 0xe2, 0x62, 0x37, 0xc7, 0xdc, 0x8e, 0x5f,
	0x47, 0x45, 0x8e, 0xfb, 0x45, 0xca, 0x8e, 0xdb,
	0x3c, 0x1b, 0x8c, 0x1a, 0x97, 0xe0, 0x96, 0xdd,
	0xa0, 0x58, 0x44, 0xe4, 0x8a, 0x3d, 0x7d, 0x4a,
	0x73, 0x94, 0x4b, 0x7a, 0x8c, 0x58, 0x9f, 0x5b
};

int
native_verified_block_manifest_sha384(dev_t device, const char *uuid,
    uint8_t digest[48])
{
	if (!digest) {
		return 0;
	}
	memset(digest, 0, 48);
	if (!uuid || strlen(uuid) != 36 ||
	    !native_verified_block_root_authorized(device)) {
		return 0;
	}
	if (!strcmp(uuid, j606f_os_vol_uuid)) {
		memcpy(digest, j606f_os_manifest_digest, 48);
		return 1;
	}
	if (!strcmp(uuid, j606f_sys_vol_uuid)) {
		memcpy(digest, j606f_sys_manifest_digest, 48);
		return 1;
	}
	return 0;
}
}
