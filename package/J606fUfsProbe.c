// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Lenovo Tab P11 (TB-J606F), SM6115P: read-only UFS diagnostic probe.
//
// Boot argument "j606f-ufs-probe":
//   1  register snapshot of UFS host, bengal GCC and apps SMMU (phase 1)
//   2  adopt the firmware's UFS controller, issue NOP OUT / DME-free query
//      reads / START STOP UNIT to the well-known LU / TEST UNIT READY /
//      READ CAPACITY(10) / READ(10) of the GPT header and entries of LUN 0,
//      then panic with a compact summary on the framebuffer panic screen.
//
// Everything is read-only on the device: no UFS register changes other than
// replacing the host's request-list pointer with our own static buffer, no
// SCSI write/unmap commands, no partition writes. The probe returns when the
// boot argument is absent.

#include <sys/types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

#define J606F_UFS_HC_BASE    0x04804000ULL
#define J606F_UFS_HC_SIZE    0x00003000ULL
#define J606F_UFS_GCC_BASE   0x01400000ULL
#define J606F_UFS_GCC_SIZE   0x001F0000ULL
#define J606F_UFS_SMMU_BASE  0x0C600000ULL
#define J606F_UFS_SMMU_SIZE  0x00080000ULL
#define J606F_UFS_STREAM     0x0100U

#define UFS_BUF_BYTES   16384U
#define UFS_UCD_OFF     4096U
#define UFS_RSP_REL     512U
#define UFS_PRDT_REL    1024U
#define UFS_DATA_OFF    8192U
#define UFS_DATA_BYTES  8192U

static uint8_t g_ufs_buf[UFS_BUF_BYTES] __attribute__((aligned(4096)));
static uintptr_t g_ufs_hc;
static uint64_t g_ufs_phys;

struct j606f_ufs_result {
	uint32_t ocs;
	uint32_t response;
	uint32_t scsi;
};

static uint32_t
j606f_ufs_r32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static void
j606f_ufs_w32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static void
j606f_ufs_zero(uint8_t *p, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		p[i] = 0;
	}
}

static void
j606f_ufs_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t
j606f_ufs_get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t
j606f_ufs_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
j606f_ufs_get_le64(const uint8_t *p)
{
	return (uint64_t)j606f_ufs_get_le32(p) |
	       ((uint64_t)j606f_ufs_get_le32(p + 4) << 32);
}

static uint64_t
j606f_ufs_cntpct(void)
{
	uint64_t v;

	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static uint64_t
j606f_ufs_cntfrq(void)
{
	uint64_t v;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	if (v < 1000000ULL || v > 1000000000ULL) {
		v = 19200000ULL;
	}
	return v;
}

static void
j606f_ufs_delay_ms(uint32_t ms)
{
	uint64_t start = j606f_ufs_cntpct();
	uint64_t ticks = (j606f_ufs_cntfrq() * (uint64_t)ms) / 1000ULL;

	while (j606f_ufs_cntpct() - start < ticks) {
		__asm__ volatile("yield");
	}
}

static void
j606f_ufs_clean(void *addr, uint32_t len)
{
	uintptr_t a = (uintptr_t)addr & ~(uintptr_t)63;
	uintptr_t end = (uintptr_t)addr + len;

	for (; a < end; a += 64) {
		__asm__ volatile("dc cvac, %0" : : "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" : : : "memory");
}

static void
j606f_ufs_clean_inv(void *addr, uint32_t len)
{
	uintptr_t a = (uintptr_t)addr & ~(uintptr_t)63;
	uintptr_t end = (uintptr_t)addr + len;

	for (; a < end; a += 64) {
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" : : : "memory");
}

static int
j606f_ufs_wait_reg(uint32_t offset, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t start = j606f_ufs_cntpct();
	uint64_t ticks = (j606f_ufs_cntfrq() * (uint64_t)ms) / 1000ULL;

	while (j606f_ufs_cntpct() - start < ticks) {
		if ((j606f_ufs_r32(g_ufs_hc, offset) & mask) == want) {
			return 1;
		}
		__asm__ volatile("yield");
	}
	return 0;
}

static int
j606f_ufs_wait_doorbell(uint32_t bit, uint32_t ms)
{
	uint64_t start = j606f_ufs_cntpct();
	uint64_t ticks = (j606f_ufs_cntfrq() * (uint64_t)ms) / 1000ULL;

	while (j606f_ufs_cntpct() - start < ticks) {
		if ((j606f_ufs_r32(g_ufs_hc, 0x58) & bit) == 0) {
			return 1;
		}
		__asm__ volatile("yield");
	}
	return 0;
}

// Sanity check that the static DMA buffer is physically contiguous, page
// aligned and below 4 GiB.
static uint64_t
j606f_ufs_buffer_phys(void)
{
	uint64_t phys = (uint64_t)ml_vtophys((vm_offset_t)(uintptr_t)g_ufs_buf);
	uint32_t off;

	if (phys == 0 || (phys & 0xFFFULL) != 0 || (phys >> 32) != 0) {
		panic("J606F-UFS buffer phys bad %llx", (unsigned long long)phys);
	}
	for (off = 4096; off < UFS_BUF_BYTES; off += 4096) {
		if ((uint64_t)ml_vtophys((vm_offset_t)(uintptr_t)(g_ufs_buf + off)) != phys + off) {
			panic("J606F-UFS buffer not contiguous at %x", off);
		}
	}
	return phys;
}

// Take over the firmware's running UFS controller request list. Matches the
// sequence in ShengUfs hostBringUp: mask interrupts, stop UTRL, point
// UTRLBA/UTRLBAU at our buffer, clear IS and start UTRL again.
static int
j606f_ufs_adopt(uint64_t phys)
{
	j606f_ufs_w32(g_ufs_hc, 0x24, 0);
	j606f_ufs_w32(g_ufs_hc, 0x60, 0);
	j606f_ufs_w32(g_ufs_hc, 0x50, (uint32_t)phys);
	j606f_ufs_w32(g_ufs_hc, 0x54, (uint32_t)(phys >> 32));
	j606f_ufs_w32(g_ufs_hc, 0x20, 0xFFFFFFFFU);
	j606f_ufs_w32(g_ufs_hc, 0x60, 1);
	return j606f_ufs_wait_reg(0x30, 0x2U, 0x2U, 1000);
}

// Submit the UPIU already prepared in g_ufs_buf via slot 0 and wait for its
// doorbell to clear. Returns 1 when the doorbell cleared, 0 on timeout.
static int
j606f_ufs_submit(void)
{
	j606f_ufs_clean(g_ufs_buf, UFS_BUF_BYTES);
	j606f_ufs_w32(g_ufs_hc, 0x20, 0xFFFFFFFFU);
	j606f_ufs_w32(g_ufs_hc, 0x58, 1);
	return j606f_ufs_wait_doorbell(1, 1000);
}

static struct j606f_ufs_result
j606f_ufs_command(uint8_t lun, const uint8_t *cdb, uint32_t cdb_len,
    int to_host, uint32_t length)
{
	struct j606f_ufs_result res;
	uint8_t *ucd = g_ufs_buf + UFS_UCD_OFF;
	uint64_t ucd_phys = g_ufs_phys + UFS_UCD_OFF;
	uint32_t direction = length ? (to_host ? 2U : 1U) : 0U;
	uint32_t i, prd_entries;

	res.ocs = 0xF;
	res.response = 0xFF;
	res.scsi = 0xFF;
	j606f_ufs_zero(g_ufs_buf, UFS_BUF_BYTES);

	ucd[0] = 0x01;                  // COMMAND UPIU
	ucd[1] = to_host ? 0x40 : 0x00; // flags: read
	ucd[2] = lun;
	ucd[3] = 0;                     // task tag
	j606f_ufs_put_be32(ucd + 12, length);
	for (i = 0; i < cdb_len && i < 16; i++) {
		ucd[16 + i] = cdb[i];
	}
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 0, 0x10000000U | (direction << 25));
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 8, 0x0FU); // OCS invalid
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 16, (uint32_t)ucd_phys);
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 20, (uint32_t)(ucd_phys >> 32));
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 24,
	    (512U >> 2) | ((UFS_RSP_REL >> 2) << 16));
	prd_entries = length ? 1U : 0U;
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 28,
	    prd_entries | ((UFS_PRDT_REL >> 2) << 16));
	if (length) {
		uint64_t data_phys = g_ufs_phys + UFS_DATA_OFF;
		uint8_t *prd = ucd + UFS_PRDT_REL;

		j606f_ufs_w32((uintptr_t)prd + 0, 0, (uint32_t)data_phys);
		j606f_ufs_w32((uintptr_t)prd + 0, 4, (uint32_t)(data_phys >> 32));
		j606f_ufs_w32((uintptr_t)prd + 0, 12, length - 1U);
	}

	if (!j606f_ufs_submit()) {
		j606f_ufs_clean_inv(g_ufs_buf, UFS_BUF_BYTES);
		return res;
	}
	j606f_ufs_clean_inv(g_ufs_buf, UFS_BUF_BYTES);
	res.ocs = *(volatile uint32_t *)(g_ufs_buf + 8) & 0xFFU;
	res.response = ucd[UFS_RSP_REL + 6];
	res.scsi = ucd[UFS_RSP_REL + 7];
	return res;
}

// NOP OUT (kind 0) or Query READ ATTRIBUTE/FLAG request (kind 1), no data.
static uint32_t
j606f_ufs_query(uint32_t kind, uint8_t opcode, uint8_t idn,
    uint32_t *value, uint32_t *resp_byte)
{
	uint8_t *ucd = g_ufs_buf + UFS_UCD_OFF;
	uint64_t ucd_phys = g_ufs_phys + UFS_UCD_OFF;
	uint32_t ocs;
	const uint8_t *rsp;

	*value = 0;
	*resp_byte = 0;
	j606f_ufs_zero(g_ufs_buf, UFS_DATA_OFF);
	if (kind == 0) {
		ucd[0] = 0x00;          // NOP OUT
	} else {
		ucd[0] = 0x16;          // QUERY REQUEST
		ucd[5] = 0x01;          // standard read request
		ucd[12] = opcode;
		ucd[13] = idn;
	}
	ucd[3] = 1;                     // task tag
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 0, 0x10000000U);
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 8, 0x0FU);
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 16, (uint32_t)ucd_phys);
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 20, (uint32_t)(ucd_phys >> 32));
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 24,
	    (512U >> 2) | ((UFS_RSP_REL >> 2) << 16));
	j606f_ufs_w32((uintptr_t)g_ufs_buf + 0, 28, (UFS_PRDT_REL >> 2) << 16);
	if (!j606f_ufs_submit()) {
		j606f_ufs_clean_inv(g_ufs_buf, UFS_BUF_BYTES);
		return 0xFU;
	}
	j606f_ufs_clean_inv(g_ufs_buf, UFS_BUF_BYTES);
	ocs = *(volatile uint32_t *)(g_ufs_buf + 8) & 0xFFU;
	rsp = ucd + UFS_RSP_REL;
	*resp_byte = ((uint32_t)rsp[0] << 8) | rsp[6];
	*value = j606f_ufs_get_be32(rsp + 20);
	return ocs;
}

static void
j606f_ufs_read_test(uintptr_t hc)
{
	struct j606f_ufs_result ssu, tur, rc, hdr_res, ent_res;
	uint32_t nop_ocs, nop_resp, pwr_before, pwr_after, qresp;
	uint32_t pow_ocs, hcs_after, last_lba, blk_size, i;
	uint32_t sig_lo, sig_hi, hdr_crc, ent_size, ent_count;
	uint64_t ent_lba, first_usable, last_usable, ent_blocks;
	uint64_t ud_first = 0, ud_last = 0;
	uint32_t ud_index = 0xFFFFFFFFU, ud_found = 0;
	const uint8_t *hdr;
	const uint8_t *ents;
	uint8_t tur_cdb[6] = { 0, 0, 0, 0, 0, 0 };
	uint8_t cap_cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	// LBA 0 is the protective MBR; the primary GPT header is at LBA 1.
	uint8_t rd_cdb[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
	uint8_t ent_cdb[10] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
	uint8_t ssu_cdb[6] = { 0x1b, 0, 0, 0, 0x10, 0 };

	g_ufs_hc = hc;
	g_ufs_phys = j606f_ufs_buffer_phys();

	if (!j606f_ufs_adopt(g_ufs_phys)) {
		panic("J606F-UFS adopt failed hcs=%08x is=%08x dbr=%08x rsr=%08x",
		    j606f_ufs_r32(hc, 0x30), j606f_ufs_r32(hc, 0x20),
		    j606f_ufs_r32(hc, 0x58), j606f_ufs_r32(hc, 0x60));
	}
	hcs_after = j606f_ufs_r32(hc, 0x30);

	nop_ocs = j606f_ufs_query(0, 0, 0, &i, &nop_resp);
	pow_ocs = j606f_ufs_query(1, 0x03, 0x02, &pwr_before, &qresp);

	ssu = j606f_ufs_command(0xD0, ssu_cdb, 6, 0, 0);
	j606f_ufs_delay_ms(80);
	(void)j606f_ufs_query(1, 0x03, 0x02, &pwr_after, &qresp);

	tur.ocs = 0xF;
	tur.response = 0xFF;
	tur.scsi = 0xFF;
	for (i = 0; i < 3; i++) {
		tur = j606f_ufs_command(0, tur_cdb, 6, 0, 0);
		if (tur.ocs == 0 && tur.scsi == 0) {
			break;
		}
		if (i == 0 && tur.ocs == 0xF) {
			panic("J606F-UFS TUR timeout\n"
			    "hcs=%08x is=%08x dbr=%08x rsr=%08x\n"
			    "utrl=%08x:%08x ie=%08x",
			    j606f_ufs_r32(hc, 0x30), j606f_ufs_r32(hc, 0x20),
			    j606f_ufs_r32(hc, 0x58), j606f_ufs_r32(hc, 0x60),
			    j606f_ufs_r32(hc, 0x54), j606f_ufs_r32(hc, 0x50),
			    j606f_ufs_r32(hc, 0x24));
		}
		j606f_ufs_delay_ms(20);
	}

	rc = j606f_ufs_command(0, cap_cdb, 10, 1, 8);
	last_lba = j606f_ufs_get_be32(g_ufs_buf + UFS_DATA_OFF);
	blk_size = j606f_ufs_get_be32(g_ufs_buf + UFS_DATA_OFF + 4);

	hdr_res = j606f_ufs_command(0, rd_cdb, 10, 1, 4096);
	hdr = g_ufs_buf + UFS_DATA_OFF;
	sig_lo = j606f_ufs_get_le32(hdr);
	sig_hi = j606f_ufs_get_le32(hdr + 4);
	hdr_crc = j606f_ufs_get_le32(hdr + 16);
	first_usable = j606f_ufs_get_le64(hdr + 40);
	last_usable = j606f_ufs_get_le64(hdr + 48);
	ent_lba = j606f_ufs_get_le64(hdr + 72);
	ent_count = j606f_ufs_get_le32(hdr + 80);
	ent_size = j606f_ufs_get_le32(hdr + 84);
	if (hdr_res.ocs != 0 || hdr_res.scsi != 0 || sig_lo != 0x20494645U ||
	    sig_hi != 0x54524150U || ent_size != 128 || ent_count == 0 ||
	    ent_lba > 0xFFFFFFFFULL) {
		panic("J606F-UFS GPT header failed\n"
		    "hcs=%08x dbr=%08x rsr=%08x\n"
		    "rc=%x/%02x/%02x last=%08x blk=%08x\n"
		    "hd=%x/%02x/%02x sig=%08x:%08x\n"
		    "elba=%llx cnt=%x esz=%x",
		    hcs_after, j606f_ufs_r32(hc, 0x58), j606f_ufs_r32(hc, 0x60),
		    rc.ocs, rc.response, rc.scsi, last_lba, blk_size,
		    hdr_res.ocs, hdr_res.response, hdr_res.scsi, sig_lo, sig_hi,
		    (unsigned long long)ent_lba, ent_count, ent_size);
	}

	ent_blocks = ((uint64_t)ent_count * (uint64_t)ent_size + blk_size - 1) / blk_size;
	if (ent_blocks > (UFS_DATA_BYTES / blk_size)) {
		ent_blocks = UFS_DATA_BYTES / blk_size;
	}
	if (ent_blocks == 0) {
		ent_blocks = 1;
	}
	ent_cdb[2] = (uint8_t)(ent_lba >> 24);
	ent_cdb[3] = (uint8_t)(ent_lba >> 16);
	ent_cdb[4] = (uint8_t)(ent_lba >> 8);
	ent_cdb[5] = (uint8_t)ent_lba;
	ent_cdb[7] = (uint8_t)(ent_blocks >> 8);
	ent_cdb[8] = (uint8_t)ent_blocks;
	ent_res = j606f_ufs_command(0, ent_cdb, 10, 1, (uint32_t)(ent_blocks * blk_size));
	ents = g_ufs_buf + UFS_DATA_OFF;
	if (ent_res.ocs == 0 && ent_res.scsi == 0) {
		uint32_t limit = (uint32_t)(ent_blocks * blk_size);
		for (i = 0; i < ent_count && (i + 1U) * 128U <= limit; i++) {
			const uint8_t *e = ents + i * 128U;
			static const char want[] = "userdata";
			uint32_t c, ok = 1;

			for (c = 0; c < 8; c++) {
				uint8_t lo = e[56 + 2 * c];
				uint8_t hi = e[57 + 2 * c];
				if (lo != (uint8_t)want[c] || hi != 0) {
					ok = 0;
					break;
				}
			}
			if (ok && e[56 + 16] == 0 && e[57 + 16] == 0) {
				ud_found = 1;
				ud_index = i;
				ud_first = j606f_ufs_get_le64(e + 32);
				ud_last = j606f_ufs_get_le64(e + 40);
				break;
			}
		}
	}

	panic("J606F-UFS read test (read-only)\n"
	    "hcs=%08x is=%08x dbr=%08x rsr=%08x\n"
	    "phys=%08x:%08x nop=%x/%04x qry=%x\n"
	    "pb=%08x pa=%08x ssu=%x/%02x/%02x\n"
	    "tur=%x/%02x/%02x rc=%x/%02x/%02x\n"
	    "last=%08x blk=%08x hd=%x/%02x/%02x\n"
	    "sig=%08x:%08x crc=%08x\n"
	    "cnt=%x esz=%x elba=%llx ent=%x/%02x/%02x\n"
	    "usable=%llx..%llx\n"
	    "ud=%x idx=%x first=%llx last=%llx",
	    hcs_after, j606f_ufs_r32(hc, 0x20), j606f_ufs_r32(hc, 0x58),
	    j606f_ufs_r32(hc, 0x60),
	    (uint32_t)g_ufs_phys, (uint32_t)(g_ufs_phys >> 32),
	    nop_ocs, nop_resp, pow_ocs,
	    pwr_before, pwr_after, ssu.ocs, ssu.response, ssu.scsi,
	    tur.ocs, tur.response, tur.scsi, rc.ocs, rc.response, rc.scsi,
	    last_lba, blk_size, hdr_res.ocs, hdr_res.response, hdr_res.scsi,
	    sig_lo, sig_hi, hdr_crc,
	    ent_count, ent_size, (unsigned long long)ent_lba,
	    ent_res.ocs, ent_res.response, ent_res.scsi,
	    (unsigned long long)first_usable, (unsigned long long)last_usable,
	    ud_found, ud_index, (unsigned long long)ud_first,
	    (unsigned long long)ud_last);
}

void
j606f_ufs_probe_run(void)
{
	int enabled = 0;
	uintptr_t hc, gcc, smmu;
	uint32_t cap, ver, hcpid, is, ie, hcs, hce;
	uint32_t utrl, utrlu, dbr, rsr, uic, a1, a2, a3;
	uint32_t uecpa, uecba, uecda, uecdl;
	uint32_t gdsc, bcr, axi, ahb, tx, rx, uni, ice, aux, sno, clk;
	uint32_t scr0, idr0, idr1, idr2;
	uint32_t n, banks, pages, matches, idx, smr, s2cr, free_idx, free_smr;
	uint32_t bank, cboff, cbar, sctlr, t2;
	uint32_t i;

	if (!PE_parse_boot_argn("j606f-ufs-probe", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}

	hc = (uintptr_t)ml_io_map((vm_offset_t)J606F_UFS_HC_BASE, (vm_size_t)J606F_UFS_HC_SIZE);
	if (hc == 0) {
		panic("J606F-UFS map failed hc=0");
	}
	if (enabled >= 2) {
		j606f_ufs_read_test(hc);
		return;
	}

	gcc = (uintptr_t)ml_io_map((vm_offset_t)J606F_UFS_GCC_BASE, (vm_size_t)J606F_UFS_GCC_SIZE);
	smmu = (uintptr_t)ml_io_map((vm_offset_t)J606F_UFS_SMMU_BASE, (vm_size_t)J606F_UFS_SMMU_SIZE);
	if (gcc == 0 || smmu == 0) {
		panic("J606F-UFS map failed hc=%lx gcc=%lx smmu=%lx",
		    (unsigned long)hc, (unsigned long)gcc, (unsigned long)smmu);
	}

	/* UFS host controller (UFSHCI standard registers, read-only). */
	cap = j606f_ufs_r32(hc, 0x00);
	ver = j606f_ufs_r32(hc, 0x08);
	hcpid = j606f_ufs_r32(hc, 0x10);
	is = j606f_ufs_r32(hc, 0x20);
	ie = j606f_ufs_r32(hc, 0x24);
	hcs = j606f_ufs_r32(hc, 0x30);
	hce = j606f_ufs_r32(hc, 0x34);
	uecpa = j606f_ufs_r32(hc, 0x38);
	uecba = j606f_ufs_r32(hc, 0x3C);
	uecda = j606f_ufs_r32(hc, 0x40);
	uecdl = j606f_ufs_r32(hc, 0x44);
	utrl = j606f_ufs_r32(hc, 0x50);
	utrlu = j606f_ufs_r32(hc, 0x54);
	dbr = j606f_ufs_r32(hc, 0x58);
	rsr = j606f_ufs_r32(hc, 0x60);
	uic = j606f_ufs_r32(hc, 0x90);
	a1 = j606f_ufs_r32(hc, 0x94);
	a2 = j606f_ufs_r32(hc, 0x98);
	a3 = j606f_ufs_r32(hc, 0x9C);

	/* SM6115 bengal GCC UFS branches, reset and GDSC (gcc-sm6115.c). */
	gdsc = j606f_ufs_r32(gcc, 0x45004);
	bcr = j606f_ufs_r32(gcc, 0x45000);
	axi = j606f_ufs_r32(gcc, 0x45010);
	ahb = j606f_ufs_r32(gcc, 0x45014);
	tx = j606f_ufs_r32(gcc, 0x45018);
	rx = j606f_ufs_r32(gcc, 0x4501C);
	uni = j606f_ufs_r32(gcc, 0x45040);
	ice = j606f_ufs_r32(gcc, 0x45044);
	aux = j606f_ufs_r32(gcc, 0x45078);
	sno = j606f_ufs_r32(gcc, 0x45098);
	clk = j606f_ufs_r32(gcc, 0x8C000);

	/* SM6115 apps SMMU-500 (0xc600000): find the UFS stream 0x100 mapping. */
	scr0 = j606f_ufs_r32(smmu, 0x0000);
	idr0 = j606f_ufs_r32(smmu, 0x0020);
	idr1 = j606f_ufs_r32(smmu, 0x0024);
	idr2 = j606f_ufs_r32(smmu, 0x0028);
	n = idr0 & 0xFFU;
	if (n > 128U) {
		n = 128U;
	}
	banks = idr1 & 0xFFU;
	pages = 1U << (((idr1 >> 28) & 7U) + 1U);
	matches = 0;
	idx = 0xFFFFFFFFU;
	smr = 0;
	s2cr = 0;
	free_idx = 0xFFFFFFFFU;
	free_smr = 0;
	for (i = 0; i < n; i++) {
		uint32_t v = j606f_ufs_r32(smmu, 0x800U + 4U * i);
		if ((v & 0x80000000U) == 0) {
			if (free_idx == 0xFFFFFFFFU) {
				free_idx = i;
				free_smr = v;
			}
			continue;
		}
		{
			uint32_t mask = (v >> 16) & 0x7FFFU;
			if ((((v ^ J606F_UFS_STREAM) & 0xFFFFU) & ~mask) == 0) {
				if (matches == 0) {
					idx = i;
					smr = v;
					s2cr = j606f_ufs_r32(smmu, 0xC00U + 4U * i);
				}
				matches++;
			}
		}
	}
	if (matches == 0) {
		idx = free_idx;
		smr = free_smr;
		s2cr = 0;
	}
	bank = s2cr & 0xFFU;
	cboff = 0;
	cbar = 0;
	sctlr = 0;
	t2 = 0;
	if (matches > 0 && bank < banks) {
		cboff = (pages + bank) * 4096U;
		if (cboff + 4U <= J606F_UFS_SMMU_SIZE) {
			sctlr = j606f_ufs_r32(smmu, cboff);
			cbar = j606f_ufs_r32(smmu, 0x1000U + 4U * bank);
			t2 = j606f_ufs_r32(smmu, 0x1800U + 4U * bank);
		}
	}

	panic("J606F-UFS probe (read-only)\n"
	    "UFS cap=%08x ver=%08x hcpid=%08x\n"
	    "UFS is=%08x ie=%08x hcs=%08x hce=%08x\n"
	    "UFS utrl=%08x:%08x dbr=%08x rsr=%08x\n"
	    "UFS uic=%08x a1=%08x a2=%08x a3=%08x\n"
	    "UFS uecpa=%08x uecba=%08x uecda=%08x uecdl=%08x\n"
	    "GCC gdsc=%08x bcr=%08x axi=%08x ahb=%08x\n"
	    "GCC tx=%08x rx=%08x uni=%08x ice=%08x\n"
	    "GCC aux=%08x sno=%08x clk=%08x\n"
	    "SMMU scr0=%08x idr0=%08x idr1=%08x idr2=%08x\n"
	    "SMMU match=%x idx=%x free=%x smr=%08x\n"
	    "SMMU s2cr=%08x bank=%x cbar=%08x sctlr=%08x\n"
	    "SMMU t2=%08x pages=%x n=%x banks=%x",
	    cap, ver, hcpid,
	    is, ie, hcs, hce,
	    utrl, utrlu, dbr, rsr,
	    uic, a1, a2, a3,
	    uecpa, uecba, uecda, uecdl,
	    gdsc, bcr, axi, ahb,
	    tx, rx, uni, ice,
	    aux, sno, clk,
	    scr0, idr0, idr1, idr2,
	    matches, idx, free_idx, smr,
	    s2cr, bank, cbar, sctlr,
	    t2, pages, n, banks);
}
