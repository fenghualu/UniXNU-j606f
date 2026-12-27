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
#include <libkern/c++/OSBoolean.h>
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
static bool j606f_ready;
static uint32_t j606f_attached;
static bool j606f_writable;
static uint32_t j606f_read_errors;
static uint32_t j606f_write_errors;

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

	memset(j606f_buf, 0, J606F_BUF_BYTES);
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
	if (!j606f_submit()) {
		j606f_clean_inv(j606f_buf, J606F_BUF_BYTES);
		return res;
	}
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
	*value = j606f_get_le32(ucd + J606F_RSP_REL + 20);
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
j606f_io_blocks(uint64_t lba, uint32_t blocks, uint8_t *data, bool write)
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
		struct j606f_ufs_status st = j606f_command(0, cdb, 10, !write, bytes);
		if (st.ocs != 0 || st.scsi != 0) {
			return false;
		}
		if (!write) {
			memcpy(data + done * j606f_block_size, j606f_buf + J606F_DATA_OFF, bytes);
		}
		done += chunk;
	}
	return true;
}

static bool
j606f_discover_userdata(uint64_t *first, uint64_t *last)
{
	uint8_t header[J606F_BLOCK];
	uint32_t hdr_crc, hdr_bytes, ent_count, ent_size, blocks;
	uint64_t ent_lba;

	if (!j606f_io_blocks(1, 1, header, false)) {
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
	if (!j606f_io_blocks(ent_lba, blocks, entries, false)) {
		return false;
	}
	uint32_t limit = blocks * j606f_block_size;
	for (uint32_t i = 0; i < ent_count && (i + 1U) * 128U <= limit; i++) {
		const uint8_t *e = entries + i * 128U;
		static const char want[] = "userdata";
		bool ok = true;
		for (uint32_t c = 0; c < 8; c++) {
			if (e[56 + 2 * c] != (uint8_t)want[c] || e[57 + 2 * c] != 0) {
				ok = false;
				break;
			}
		}
		if (ok && e[56 + 16] == 0 && e[57 + 16] == 0) {
			*first = j606f_get_le64(e + 32);
			*last = j606f_get_le64(e + 40);
			return *last > *first && *last <= J606F_MAX_LBA;
		}
	}
	return false;
}

// IOKit lifecycle. The original IOStorageFamily/IOBlockStorageDevice ABI is
// not present in the public-source kernel: binding an IOBlockStorageDevice
// subclass requires a kernelcache interface audit for the original metaclass
// and vtable (see docs/ufs-sm6115.md). Until that audit is available this
// provider is an IOService that owns the UFS transport, parses LUN 0 GPT and
// exposes a C read ABI for kernel-stage verification, publishing its geometry
// in the IOKit registry.
class J606fUfsBlock : public IOService {
	OSDeclareDefaultStructors(J606fUfsBlock)
public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;
};

OSDefineMetaClassAndStructors(J606fUfsBlock, IOService)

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
	if (!j606f_gate) {
		j606f_gate = IOLockAlloc();
	}
	if (!j606f_gate) {
		panic("J606F-UFS block: lock allocation failed");
	}
	int diag = 0, writable = 0;
	PE_parse_boot_argn("j606f-ufs-block-probe", &diag, sizeof(diag));
	PE_parse_boot_argn("j606f-ufs-write", &writable, sizeof(writable));
	j606f_writable = (writable == 1);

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
	uint32_t last_lba = j606f_get_le32(j606f_buf + J606F_DATA_OFF);
	j606f_block_size = j606f_get_le32(j606f_buf + J606F_DATA_OFF + 4);
	if (rc.ocs != 0 || rc.scsi != 0 || j606f_block_size != J606F_BLOCK) {
		panic("J606F-UFS block: capacity failed %x/%02x/%02x last=%08x blk=%08x",
		    rc.ocs, rc.response, rc.scsi, last_lba, j606f_block_size);
	}
	if (!j606f_discover_userdata(&j606f_ud_first, &j606f_ud_last) ||
	    j606f_ud_last > (uint64_t)last_lba) {
		panic("J606F-UFS block: GPT userdata not found last=%08x", last_lba);
	}
	j606f_ready = true;
	j606f_attached = 1;
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty("j606f-ufs-userdata-first-lba", (unsigned long long)j606f_ud_first, 64);
	setProperty("j606f-ufs-userdata-last-lba", (unsigned long long)j606f_ud_last, 64);
	setProperty("j606f-ufs-block-size", (unsigned long long)j606f_block_size, 64);
	setProperty("j606f-ufs-read-only", j606f_writable ? kOSBooleanFalse : kOSBooleanTrue);
	registerService();

	if (diag) {
		uint8_t probe[J606F_BLOCK];
		bool ok = j606f_io_blocks(j606f_ud_first, 1, probe, false);
		panic("J606F-UFS block ready (read-only)\n"
		    "hcs=%08x dbr=%08x rsr=%08x phys=%08x:%08x\n"
		    "cap=%08x blk=%08x ud=%llx..%llx ro=%x\n"
		    "first=%08x:%08x:%08x:%08x",
		    j606f_rd32(j606f_hc, 0x30), j606f_rd32(j606f_hc, 0x58),
		    j606f_rd32(j606f_hc, 0x60),
		    (uint32_t)j606f_phys, (uint32_t)(j606f_phys >> 32),
		    last_lba, j606f_block_size,
		    (unsigned long long)j606f_ud_first,
		    (unsigned long long)j606f_ud_last,
		    j606f_writable ? 0U : 1U,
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
	j606f_ready = false;
	j606f_attached = 0;
	IOService::stop(provider);
}

void
J606fUfsBlock::free()
{
	if (j606f_dma) {
		j606f_dma->release();
		j606f_dma = nullptr;
	}
	j606f_buf = nullptr;
	j606f_hc_map = OSSharedPtr<IOMemoryMap>();
	j606f_hc = 0;
	if (j606f_gate) {
		IOLockFree(j606f_gate);
		j606f_gate = nullptr;
	}
	IOService::free();
}

extern "C" {
uint32_t j606f_ufs_block_attached(void) { return j606f_attached; }
int j606f_ufs_block_geometry(uint64_t *first, uint64_t *last, uint32_t *block_size)
{
	if (!j606f_ready || !first || !last || !block_size) {
		return 0;
	}
	*first = j606f_ud_first;
	*last = j606f_ud_last;
	*block_size = j606f_block_size;
	return 1;
}
int j606f_ufs_block_read(uint64_t first_lba, uint32_t blocks, void *dest)
{
	if (!j606f_ready || !dest || blocks == 0 ||
	    first_lba < j606f_ud_first || first_lba > j606f_ud_last ||
	    (uint64_t)blocks > j606f_ud_last - first_lba + 1ULL) {
		return 0;
	}
	IOLockLock(j606f_gate);
	int ok = j606f_io_blocks(first_lba, blocks, (uint8_t *)dest, false) ? 1 : 0;
	if (!ok) {
		j606f_read_errors++;
	}
	IOLockUnlock(j606f_gate);
	return ok;
}
int j606f_ufs_block_write(uint64_t first_lba, uint32_t blocks, const void *src)
{
	if (!j606f_ready || !j606f_writable || !src || blocks == 0 ||
	    first_lba < j606f_ud_first || first_lba > j606f_ud_last ||
	    (uint64_t)blocks > j606f_ud_last - first_lba + 1ULL) {
		return 0;
	}
	IOLockLock(j606f_gate);
	int ok = j606f_io_blocks(first_lba, blocks, (uint8_t *)src, true) ? 1 : 0;
	if (!ok) {
		j606f_write_errors++;
	}
	IOLockUnlock(j606f_gate);
	return ok;
}
}
