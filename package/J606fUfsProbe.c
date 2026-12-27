// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Lenovo Tab P11 (TB-J606F), SM6115P: read-only UFS/GCC/SMMU diagnostic probe.
//
// Opt-in with the boot argument "j606f-ufs-probe=1". It maps the UFS host,
// bengal GCC and apps SMMU-500 windows, reads the controller/link state and the
// stream-match entry for the UFS stream (0x100), then panics with a compact
// summary so the framebuffer panic screen shows it. Nothing is written to any
// register or device. The probe returns immediately when the argument is absent.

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

static uint32_t
j606f_ufs_r32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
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
	gcc = (uintptr_t)ml_io_map((vm_offset_t)J606F_UFS_GCC_BASE, (vm_size_t)J606F_UFS_GCC_SIZE);
	smmu = (uintptr_t)ml_io_map((vm_offset_t)J606F_UFS_SMMU_BASE, (vm_size_t)J606F_UFS_SMMU_SIZE);
	if (hc == 0 || gcc == 0 || smmu == 0) {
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
