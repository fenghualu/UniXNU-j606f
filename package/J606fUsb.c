// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * gta4l Rung U1 USB bring-up (18-only, default-on; j606f-usb=<mask> overrides
 * the stage mask and 0 disables it).
 *
 * Stage bits: 1 read-only handoff audit, 2 GCC/BCR/QUSB2 PHY init,
 * 4 QSCRATCH UTMI select + DWC3 HS device start. The stages run in a
 * kernel thread after 8 s so the persistent log ring is active and every
 * line is flushed before the next risky access. No PMIC write is made;
 * PMI632 is read through the SPMI observer only (gating the PHY reset on
 * APSD completion and the VBUS override on USBIN plug + APSD done).
 * Ported from LineageOS phy-msm-qusb.c, dwc3-qcom.c, dwc3 core/gadget,
 * gcc-bengal.c and the live.dts board pairs recorded in
 * docs/usb-and-recovery-reboot-plan.md section 3.
 */
#include <sys/types.h>
#include <sys/systm.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/debug.h>

#include "J606fUsbCore.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void thread_terminate(thread_t thread);
extern void FlushPoC_DcacheRegion(vm_offset_t, size_t);
static int j606f_reset_recovery(void);
static int j606f_reset_fastboot(void);
extern int j606f_pon_restart_bootloader(void) __attribute__((weak_import));
extern int j606f_pon_read_spare(void) __attribute__((weak_import));
extern int j606f_ufs_boot_locate(void) __attribute__((weak_import));
extern int j606f_ufs_boot_begin(uint32_t total)
    __attribute__((weak_import));
extern int j606f_ufs_boot_write(uint32_t offset, const void *buf,
    uint32_t len) __attribute__((weak_import));
extern int j606f_ufs_boot_end(uint32_t total)
    __attribute__((weak_import));
extern int j606f_ufs_boot_diag(char *out, unsigned cap)
    __attribute__((weak_import));

static char usb_boot_diag[160];

int
j606f_usb_flash_begin(uint32_t total)
{
	if (j606f_ufs_boot_begin == 0) {
		return -1;
	}
	return j606f_ufs_boot_begin(total);
}

int
j606f_usb_flash_write(uint32_t offset, const uint8_t *buf, uint32_t len)
{
	if (j606f_ufs_boot_write == 0) {
		return -1;
	}
	return j606f_ufs_boot_write(offset, (const void *)buf, len);
}

int
j606f_usb_flash_end(uint32_t total)
{
	if (j606f_ufs_boot_end == 0) {
		return -1;
	}
	return j606f_ufs_boot_end(total);
}
extern void *IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    uint64_t *physicalAddress);

#define USB_LOG(fmt, ...) do { \
	kprintf("J606F-USB " fmt "\n", ##__VA_ARGS__); \
	j606f_log_flush_now(); \
} while (0)

#define j606f_log_flush_now() ((void)0)

/* The original-family display probe is linked in a late archive after the
 * reference kernel pass, so its diagnostics cannot be referenced directly
 * from this archive.  The probe registers its formatter here at probe
 * entry; until then the state line reports "legacy=unbound". */
typedef unsigned (*j606f_usb_legacy_diag_t)(char *out, unsigned cap);
static j606f_usb_legacy_diag_t usb_legacy_diag;
static struct j606f_usb_gadget *usb_state_gadget;
static int usb_step_limit = 99;

#define USB_STEP_DONE(n) do { \
	if (usb_step_limit <= (n)) { \
		USB_LOG("step %d done", (n)); \
		return 1; \
	} \
} while (0)

void
j606f_usb_legacy_bind(j606f_usb_legacy_diag_t diagnostics)
{
	usb_legacy_diag = diagnostics;
}

static unsigned
usb_bus_state(void *ctx, char *out, uint32_t cap)
{
	unsigned at;
	unsigned n;
	unsigned room;

	(void)ctx;
	if (out == 0 || cap < 64u) {
		return 0u;
	}
	at = (unsigned)snprintf(out, cap, "J606F-USB state ");
	if (at >= cap) {
		at = cap - 1u;
	}
	room = cap - at - 1u;
	if (usb_legacy_diag != 0) {
		n = usb_legacy_diag(out + at, room);
		if (n > room) {
			n = room;
		}
		at += n;
	} else {
		n = (unsigned)snprintf(out + at, cap - at,
		    "legacy=unbound");
		at += n > room ? room : n;
	}
	room = cap - at - 1u;
	if (usb_state_gadget != 0 && room > 0u) {
		n = (unsigned)snprintf(out + at, cap - at,
		    " u=%u/%u/%u/%u/%u/%u bf=%u/%u/%u/%u",
		    usb_state_gadget->events, usb_state_gadget->setups,
		    usb_state_gadget->rx_packets,
		    usb_state_gadget->rx_bytes,
		    usb_state_gadget->tx_done,
		    usb_state_gadget->bulk_in_busy,
		    usb_state_gadget->flash_state,
		    usb_state_gadget->flash_got,
		    usb_state_gadget->flash_total,
		    usb_state_gadget->flash_err);
		at += n > room ? room : n;
		room = cap - at - 1u;
		if (room > 0u && usb_boot_diag[0] != 0) {
			n = (unsigned)snprintf(out + at, cap - at,
			    " bd=%s", usb_boot_diag);
			at += n > room ? room : n;
		}
	}
	if (at + 2u >= cap) {
		at = cap - 2u;
	}
	out[at++] = '\n';
	out[at] = 0;
	return at;
}

/* GCC (gcc-bengal.c). */
#define USB_GCC_BASE 0x01400000u
#define USB_GCC_SIZE 0x000a0000u
#define USB_GCC_GDSC 0x0001a004u
#define USB_GCC_BCR_USB30 0x0001a000u
#define USB_GCC_BCR_QUSB2 0x0001c000u
#define USB_GCC_BCR_AHB2PHY 0x0001d000u
#define USB_GCC_MASTER_CFG 0x0001a010u
#define USB_GCC_SLEEP_CFG 0x0001a014u
#define USB_GCC_MOCK_UTMI_CFG 0x0001a018u
#define USB_GCC_MASTER_RCG 0x0001a01cu
#define USB_GCC_MOCK_UTMI_RCG 0x0001a034u
#define USB_GCC_MOCK_UTMI_DIV 0x0001a04cu
#define USB_GCC_PHY_AUX_RCG 0x0001a060u
#define USB_GCC_PHY_C0M_AUX_CFG 0x0001a054u
#define USB_GCC_PHY_PIPE_CFG 0x0001a058u
#define USB_GCC_SYS_NOC_CFG 0x0001a080u
#define USB_GCC_CFG_NOC_CFG 0x0001a084u
#define USB_GCC_AHB2PHY_USB_CFG 0x0001d008u
#define USB_GCC_CLKREF_CFG 0x0009f000u

/* QUSB2 PHY (phy-msm-qusb.c). */
#define USB_QUSB2_BASE 0x01613000u
#define USB_QUSB2_SIZE 0x00001000u
#define USB_EUD_BASE 0x01612000u
#define USB_QUSB2_PLL_TEST 0x04u
#define USB_QUSB2_PLL_TUNE 0x08u
#define USB_QUSB2_PLL_USER_CTL1 0x0cu
#define USB_QUSB2_PLL_USER_CTL2 0x10u
#define USB_QUSB2_PLL_PWR_CTRL 0x18u
#define USB_QUSB2_PLL_AUTOPGM_CTL1 0x1cu
#define USB_QUSB2_PLL_STATUS 0x38u
#define USB_QUSB2_PORT_TUNE1 0x80u
#define USB_QUSB2_PORT_TUNE2 0x84u
#define USB_QUSB2_PORT_TUNE3 0x88u
#define USB_QUSB2_PORT_TUNE4 0x8cu
#define USB_QUSB2_PORT_TUNE5 0x90u
#define USB_QUSB2_PORT_TEST2 0x9cu
#define USB_QUSB2_PORT_POWERDOWN 0xb4u
#define USB_QUSB2_PORT_INTR_CTRL 0xbcu
#define USB_QUSB2_PLL_LOCK (1u << 5)
#define USB_QUSB2_POWERDOWN (1u << 0)
#define USB_QUSB2_FREEZIO_N (1u << 1)
#define USB_QUSB2_CLAMP_N_EN (1u << 5)
#define USB_QUSB2_DISABLE (USB_QUSB2_CLAMP_N_EN | USB_QUSB2_FREEZIO_N | \
	USB_QUSB2_POWERDOWN)
#define USB_QUSB2_ENABLE (USB_QUSB2_CLAMP_N_EN | USB_QUSB2_FREEZIO_N)
#define USB_QUSB2_PLL_TEST_SE (1u << 7)
#define USB_TCSR_CLAMP_BASE 0x003cb000u
#define USB_TCSR_CLAMP_SIZE 0x00001000u
#define USB_TCSR_CLAMP_OFF 0x250u
#define USB_EFUSE_BASE 0x01b40000u
#define USB_EFUSE_SIZE 0x00001000u
#define USB_EFUSE_TUNE2_OFF 0x258u

/* DWC3 core and QSCRATCH (dwc3-core.h, dwc3-qcom.c). */
#define USB_DWC3_BASE 0x04e00000u
#define USB_DWC3_SIZE 0x00010000u
#define USB_DWC3_GCTL 0xc110u
#define USB_DWC3_GSNPSID 0xc120u
#define USB_DWC3_GUSB2PHYCFG 0xc200u
#define USB_DWC3_GUSB3PIPECTL 0xc2c0u
#define USB_DWC3_GEVNTADRLO 0xc400u
#define USB_DWC3_GEVNTADRHI 0xc404u
#define USB_DWC3_GEVNTSIZ 0xc408u
#define USB_DWC3_GEVNTCOUNT 0xc40cu
#define USB_DWC3_GHWPARAMS0 0xc140u
#define USB_DWC3_GHWPARAMS1 0xc144u
#define USB_DWC3_GHWPARAMS2 0xc148u
#define USB_DWC3_GHWPARAMS3 0xc14cu
#define USB_DWC3_GHWPARAMS4 0xc150u
#define USB_DWC3_GHWPARAMS6 0xc158u
#define USB_DWC3_DCFG 0xc700u
#define USB_DWC3_DCTL 0xc704u
#define USB_DWC3_DEVTEN 0xc708u
#define USB_DWC3_DSTS 0xc70cu
#define USB_DWC3_GCTL_PRTCAP_DEVICE (2u << 12)
#define USB_DWC3_GCTL_PRTCAP_MASK (3u << 12)
#define USB_DWC3_GUSB2PHYCFG_SUSPHY (1u << 6)
#define USB_DWC3_GUSB2PHYCFG_ENBLSLPM (1u << 8)
#define USB_DWC3_GUSB2PHYCFG_ULPI_UTMI (1u << 4)
#define USB_DWC3_GUSB2PHYCFG_PHYIF_MASK (1u << 3)
#define USB_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK (0xfu << 10)
#define USB_DWC3_GUSB2PHYCFG_UTMI8_TRDTIM (9u << 10)
#define USB_DWC3_DCFG_SPEED_MASK 0x7u
#define USB_DWC3_DCFG_DEVADDR_MASK (0x7fu << 3)
#define USB_DWC3_DCTL_RUN_STOP (1u << 31)
#define USB_DWC3_DCTL_CSFTRST (1u << 30)
#define USB_DWC3_DCTL_KEEP_CONNECT (1u << 19)
#define USB_DWC3_DSTS_DEVCTRLHLT (1u << 22)
#define USB_DWC3_EVENT_SIZE 4096u
#define USB_QSCRATCH_BASE 0x04ef8800u
#define USB_QSCRATCH_SIZE 0x00000400u
#define USB_QSCRATCH_GENERAL_CFG 0x08u
#define USB_SCRATCH_HS_PHY_CTRL 0x10u
#define USB_SCRATCH_SS_PHY_CTRL 0x30u
#define USB_SCRATCH_PIPE_UTMI_CLK_SEL (1u << 0)
#define USB_SCRATCH_PIPE3_PHYSTATUS_SW (1u << 3)
#define USB_SCRATCH_PIPE_UTMI_CLK_DIS (1u << 8)
#define USB_SCRATCH_UTMI_OTG_VBUS_VALID (1u << 20)
#define USB_SCRATCH_SW_SESSVLD_SEL (1u << 28)
#define USB_SCRATCH_LANE0_PWR_PRESENT (1u << 24)

/* SPMI observer (PMI632 USID 2, read-only). */
#define USB_SPMI_CORE_BASE 0x01c40000u
#define USB_SPMI_CORE_SIZE 0x00003000u
#define USB_SPMI_CNFG_BASE 0x01c0a000u
#define USB_SPMI_CNFG_SIZE 0x00001000u
#define USB_SPMI_OBS_BASE 0x03e00000u
#define USB_SPMI_OBS_SIZE 0x00100000u
#define USB_SPMI_VERSION 0x0000u
#define USB_SPMI_FEATURES 0x0004u
#define USB_SPMI_MAP_V5 0x0900u
#define USB_SPMI_MAP_V7 0x2000u
#define USB_SPMI_APID_MAX 512u
#define USB_SPMI_OBS_CMD 0x00u
#define USB_SPMI_OBS_STATUS 0x08u
#define USB_SPMI_OBS_RDATA0 0x18u
#define USB_SPMI_STATUS_DONE (1u << 0)
#define USB_SPMI_STATUS_ERRORS 0x0eu
#define USB_SPMI_CMD_READ 15u
#define USB_SPMI_POLL_LIMIT 10000u
#define USB_PMI632_USBIN_PPID 0x213u
#define USB_PMI632_USBIN_RT_STS 0x10u
#define USB_PMI632_USBIN_STATUS 0x06u
#define USB_PMI632_APSD_STATUS 0x07u
#define USB_PMI632_APSD_RESULT 0x08u
#define USB_PMI632_APSD_DONE (1u << 0)
#define USB_PMI632_USBIN_PLUGIN (1u << 4)
#define USB_PMI632_TYPEC_PPID 0x215u
#define USB_PMI632_TYPEC_STATUS 0x06u

/* apps_smmu stream audit (read-only). */
#define USB_SMMU_BASE 0x0c600000u
#define USB_SMMU_SIZE 0x00080000u
#define USB_SMMU_SCR0 0x0000u
#define USB_SMMU_ID0 0x0020u
#define USB_SMMU_ID1 0x0024u
#define USB_SMMU_ID2 0x0028u
#define USB_SMMU_GFSR 0x0048u
#define USB_SMMU_GFSYNR0 0x0050u
#define USB_SMMU_SMR(n) (0x0800u + 4u * (n))
#define USB_SMMU_S2CR(n) (0x0c00u + 4u * (n))
#define USB_SMMU_MAX_STREAMS 128u
#define USB_SMMU_STREAM_SID 0x120u
#define USB_SMMU_ID1_PAGESIZE (1u << 31)
#define USB_SMMU_ID1_NUMPAGENDXB_MASK 0x7u
#define USB_SMMU_ID1_NUMCB_MASK 0xffu
#define USB_SMMU_CB_SCTLR 0x0000u
#define USB_SMMU_CB_TTBR0 0x0020u
#define USB_SMMU_CB_TCR 0x0030u
#define USB_SMMU_CB_MAIR0 0x0038u
#define USB_SMMU_CB_FSR 0x0058u
#define USB_SMMU_CB_FAR 0x0060u
#define USB_SMMU_CB_FSYNR0 0x0068u

struct usb_qusb2_pair {
	uint32_t offset;
	uint32_t value;
};

/* qcom,qusb-phy-init-seq from live.dts (value, offset pairs). */
/* qcom,qusb-phy-init-seq from the j606f stock DT (value, offset pairs):
 * <0xF8 0x80 0x73 0x84 0x93 0x88 0xC7 0x8C 0x11 0x90 0x30 0x08 0x79 0x0C
 *  0x21 0x10 0x14 0x9C 0x80 0x04 0x9F 0x1C 0x00 0x18>. */
static const struct usb_qusb2_pair usb_qusb2_init_seq[] = {
	{ USB_QUSB2_PORT_TUNE1, 0xf8u },
	{ USB_QUSB2_PORT_TUNE2, 0x73u },
	{ USB_QUSB2_PORT_TUNE3, 0x93u },
	{ USB_QUSB2_PORT_TUNE4, 0xc7u },
	{ USB_QUSB2_PORT_TUNE5, 0x11u },
	{ USB_QUSB2_PLL_TUNE, 0x30u },
	{ USB_QUSB2_PLL_USER_CTL1, 0x79u },
	{ USB_QUSB2_PLL_USER_CTL2, 0x21u },
	{ USB_QUSB2_PORT_TEST2, 0x14u },
	{ USB_QUSB2_PLL_TEST, 0x80u },
	{ USB_QUSB2_PLL_AUTOPGM_CTL1, 0x9fu },
	{ USB_QUSB2_PLL_PWR_CTRL, 0x00u },
};

struct usb_spmi {
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uint32_t map_offset;
	uint32_t stride;
	uint32_t count;
	uint16_t map[4096];
	int ready;
};

struct usb_ctx {
	uintptr_t gcc;
	uintptr_t qusb2;
	uintptr_t eud;
	uintptr_t tcsr;
	uintptr_t efuse;
	uintptr_t dwc3;
	uintptr_t qs;
	uintptr_t smmu;
	struct usb_spmi spmi;
	void *evbuf;
	uint64_t evphys;
	void *ctrlbuf;
	uint64_t ctrlphys;
	void *trbbuf;
	uint64_t trbphys;
	void *databuf;
	uint64_t dataphys;
	struct j606f_usb_gadget gadget;
	int gadget_ready;
};

static struct usb_ctx usb;
static volatile int usb_started;
static void usb_thread(void *, wait_result_t);

void j606f_usb_start(void);

static inline uint32_t
usb_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
usb_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static uint32_t
usb_rmw(uintptr_t base, uint32_t offset, uint32_t clear_mask,
    uint32_t set_mask)
{
	uint32_t value = usb_read32(base, offset);

	value &= ~clear_mask;
	value |= set_mask;
	usb_write32(base, offset, value);
	return value;
}

static uint32_t
usb_bus_read32(void *ctx, uint32_t offset)
{
	(void)ctx;
	return usb_read32(usb.dwc3, offset);
}

static void
usb_bus_write32(void *ctx, uint32_t offset, uint32_t value)
{
	(void)ctx;
	usb_write32(usb.dwc3, offset, value);
}

static void
usb_bus_flush(void *ctx, void *addr, uint32_t length)
{
	(void)ctx;
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)addr, length);
}

static void
usb_bus_delay(void *ctx)
{
	(void)ctx;
	IODelay(1);
}

static void
usb_bus_log(void *ctx, const char *msg, uint32_t a, uint32_t b)
{
	(void)ctx;
	USB_LOG("enum %s a=%08x b=%08x", msg, a, b);
}

static const struct j606f_usb_bus usb_bus = {
	.read32 = usb_bus_read32,
	.write32 = usb_bus_write32,
	.flush = usb_bus_flush,
	.delay = usb_bus_delay,
	.log = usb_bus_log,
	.state = usb_bus_state,
	.ctx = 0,
};

static uintptr_t
usb_map(uintptr_t *slot, uint32_t phys, uint32_t size, const char *name)
{
	if (*slot == 0u) {
		*slot = (uintptr_t)ml_io_map(phys, size);
		if (*slot == 0u) {
			USB_LOG("map %s fail", name);
		}
	}
	return *slot;
}

static int
usb_spmi_open(struct usb_spmi *s)
{
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uint32_t version;
	uint32_t apid;
	uint32_t i;

	if (s->ready) {
		return 1;
	}
	core = ml_io_map(USB_SPMI_CORE_BASE, USB_SPMI_CORE_SIZE);
	cnfg = ml_io_map(USB_SPMI_CNFG_BASE, USB_SPMI_CNFG_SIZE);
	obs = ml_io_map(USB_SPMI_OBS_BASE, USB_SPMI_OBS_SIZE);
	if (core == 0u || cnfg == 0u || obs == 0u) {
		return 0;
	}
	s->core = core;
	s->cnfg = cnfg;
	s->obs = obs;
	version = usb_read32(core, USB_SPMI_VERSION);
	if (version >= 0x50000000u && version < 0x70000000u) {
		s->map_offset = USB_SPMI_MAP_V5;
		s->stride = 0x80u;
	} else if (version >= 0x70000000u && version < 0x80000000u) {
		s->map_offset = USB_SPMI_MAP_V7;
		s->stride = 0x20u;
	} else {
		return 0;
	}
	s->count = usb_read32(core, USB_SPMI_FEATURES) & 0x7ffu;
	if (s->count > USB_SPMI_APID_MAX) {
		s->count = USB_SPMI_APID_MAX;
	}
	for (i = 0; i < 4096u; i++) {
		s->map[i] = 0xffffu;
	}
	for (apid = 0; apid < s->count; apid++) {
		uint32_t value = usb_read32(core,
		    s->map_offset + 4u * apid);
		uint32_t ppid;

		if (value == 0u) {
			continue;
		}
		ppid = (value >> 8) & 0xfffu;
		if (s->map[ppid] == 0xffffu) {
			s->map[ppid] = (uint16_t)apid;
		}
	}
	s->ready = 1;
	return 1;
}

/* Read-only SPMI observer transaction; the command word is the only store. */
static int
usb_spmi_read8(struct usb_spmi *s, uint32_t ppid, uint32_t offset)
{
	uint16_t apid;
	uintptr_t channel;
	uint32_t command;
	uint32_t status = 0;
	uint32_t i;

	if (!s->ready) {
		return -1;
	}
	apid = s->map[ppid & 0xfffu];
	if (apid == 0xffffu) {
		return -1;
	}
	channel = s->obs + s->stride * (uint32_t)apid;
	command = (USB_SPMI_CMD_READ << 27) | ((offset & 0xffu) << 4);
	usb_write32(channel, USB_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < USB_SPMI_POLL_LIMIT; i++) {
		status = usb_read32(channel, USB_SPMI_OBS_STATUS);
		if (status & USB_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & USB_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & USB_SPMI_STATUS_ERRORS) {
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	return (int)(usb_read32(channel, USB_SPMI_OBS_RDATA0) & 0xffu);
}

static int
usb_pmi_read(int *plug, int *usbin, int *apsd, int *apsd_res, int *typec)
{
	struct usb_spmi *s = &usb.spmi;

	if (!usb_spmi_open(s)) {
		*plug = -1;
		*usbin = -1;
		*apsd = -1;
		*apsd_res = -1;
		*typec = -1;
		return 0;
	}
	*plug = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_USBIN_RT_STS);
	*usbin = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_USBIN_STATUS);
	*apsd = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_APSD_STATUS);
	*apsd_res = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_APSD_RESULT);
	*typec = usb_spmi_read8(s, USB_PMI632_TYPEC_PPID,
	    USB_PMI632_TYPEC_STATUS);
	return *plug >= 0 && *apsd >= 0;
}

static void
usb_audit_gcc(void)
{
	static const uint32_t clks[] = {
		USB_GCC_MASTER_CFG, USB_GCC_SLEEP_CFG, USB_GCC_MOCK_UTMI_CFG,
		USB_GCC_PHY_C0M_AUX_CFG, USB_GCC_PHY_PIPE_CFG,
		USB_GCC_SYS_NOC_CFG, USB_GCC_CFG_NOC_CFG,
		USB_GCC_AHB2PHY_USB_CFG, USB_GCC_CLKREF_CFG,
	};
	uint32_t i;
	uint32_t v;

	v = usb_read32(usb.gcc, USB_GCC_GDSC);
	USB_LOG("audit gdsc=%08x on=%d", v, j606f_usb_gdsc_on(v));
	for (i = 0; i < sizeof(clks) / sizeof(clks[0]); i++) {
		v = usb_read32(usb.gcc, clks[i]);
		USB_LOG("audit clk off=%05x cbcr=%08x en=%d", clks[i], v,
		    j606f_usb_clk_enabled(v));
	}
	USB_LOG("audit gcc rcg master=%08x mutmi=%08x div=%08x aux=%08x",
	    usb_read32(usb.gcc, USB_GCC_MASTER_RCG),
	    usb_read32(usb.gcc, USB_GCC_MOCK_UTMI_RCG),
	    usb_read32(usb.gcc, USB_GCC_MOCK_UTMI_DIV),
	    usb_read32(usb.gcc, USB_GCC_PHY_AUX_RCG));
	USB_LOG("audit gcc bcr usb30=%08x qusb2=%08x ahb2phy=%08x",
	    usb_read32(usb.gcc, USB_GCC_BCR_USB30),
	    usb_read32(usb.gcc, USB_GCC_BCR_QUSB2),
	    usb_read32(usb.gcc, USB_GCC_BCR_AHB2PHY));
}

static void
usb_audit_dwc3(void)
{
	uint32_t gdsc = usb_read32(usb.gcc, USB_GCC_GDSC);
	uint32_t master = usb_read32(usb.gcc, USB_GCC_MASTER_CFG);
	uint32_t id;
	uint32_t dsts;
	uint32_t ghw1;

	if (!j606f_usb_gdsc_on(gdsc) || !j606f_usb_clk_enabled(master)) {
		USB_LOG("audit dwc3 skip gdsc=%d master=%d",
		    j606f_usb_gdsc_on(gdsc),
		    j606f_usb_clk_enabled(master));
		return;
	}
	id = usb_read32(usb.dwc3, USB_DWC3_GSNPSID);
	ghw1 = usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS1);
	USB_LOG("audit dwc3 id=%08x gctl=%08x ghw0=%08x ghw1=%08x "
	    "ghw2=%08x ghw3=%08x",
	    id, usb_read32(usb.dwc3, USB_DWC3_GCTL),
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS0), ghw1,
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS2),
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS3));
	USB_LOG("audit dwc3 ghw4=%08x ghw6=%08x g2cfg=%08x g3pipectl=%08x",
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS4),
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS6),
	    usb_read32(usb.dwc3, USB_DWC3_GUSB2PHYCFG),
	    usb_read32(usb.dwc3, USB_DWC3_GUSB3PIPECTL));
	USB_LOG("audit dwc3 dcfg=%08x dctl=%08x devten=%08x",
	    usb_read32(usb.dwc3, USB_DWC3_DCFG),
	    usb_read32(usb.dwc3, USB_DWC3_DCTL),
	    usb_read32(usb.dwc3, USB_DWC3_DEVTEN));
	dsts = usb_read32(usb.dwc3, USB_DWC3_DSTS);
	USB_LOG("audit dwc3 dsts=%08x speed=%u link=%u gevt=%08x/%08x "
	    "gevtsiz=%08x gevtcnt=%08x",
	    dsts, j606f_usb_dsts_speed(dsts),
	    j606f_usb_dsts_link(dsts),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRLO),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRHI),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTSIZ),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTCOUNT));
	USB_LOG("audit qscratch general=%08x hs=%08x ss=%08x",
	    usb_read32(usb.qs, USB_QSCRATCH_GENERAL_CFG),
	    usb_read32(usb.qs, USB_SCRATCH_HS_PHY_CTRL),
	    usb_read32(usb.qs, USB_SCRATCH_SS_PHY_CTRL));
}

static void
usb_audit_qusb2(void)
{
	uint32_t ahb = usb_read32(usb.gcc, USB_GCC_AHB2PHY_USB_CFG);
	uint32_t eud;

	if (!j606f_usb_clk_enabled(ahb)) {
		USB_LOG("audit qusb2 skip ahb2phy=%08x", ahb);
		return;
	}
	eud = usb_read32(usb.eud, 0);
	USB_LOG("audit qusb2 eud=%08x pll_test=%02x tune=%02x u1=%02x "
	    "u2=%02x pwr=%02x autopgm=%02x status=%02x",
	    eud,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_TEST) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_TUNE) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_USER_CTL1) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_USER_CTL2) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_PWR_CTRL) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_AUTOPGM_CTL1) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_STATUS) & 0xffu);
	USB_LOG("audit qusb2 t1=%02x t2=%02x t3=%02x t4=%02x t5=%02x "
	    "test2=%02x pdown=%02x intr=%02x",
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE1) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE2) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE3) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE4) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE5) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TEST2) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_INTR_CTRL) & 0xffu);
}

static void
usb_audit_smmu(void)
{
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t gfsr;
	uint32_t nsmrg;
	uint32_t index;
	uint32_t found = 0;

	scr0 = usb_read32(usb.smmu, USB_SMMU_SCR0);
	id0 = usb_read32(usb.smmu, USB_SMMU_ID0);
	id1 = usb_read32(usb.smmu, USB_SMMU_ID1);
	id2 = usb_read32(usb.smmu, USB_SMMU_ID2);
	gfsr = usb_read32(usb.smmu, USB_SMMU_GFSR);
	USB_LOG("audit smmu scr0=%08x id0=%08x id1=%08x id2=%08x "
	    "gfsr=%08x gfsynr0=%08x", scr0, id0, id1, id2, gfsr,
	    usb_read32(usb.smmu, USB_SMMU_GFSYNR0));
	nsmrg = id0 & 0xffu;
	if (nsmrg > USB_SMMU_MAX_STREAMS) {
		nsmrg = USB_SMMU_MAX_STREAMS;
	}
	for (index = 0; index < nsmrg; index++) {
		uint32_t smr = usb_read32(usb.smmu, USB_SMMU_SMR(index));
		uint32_t s2cr;

		if ((smr & 0x80000000u) == 0u) {
			continue;
		}
		if ((smr & 0xffffu) != USB_SMMU_STREAM_SID) {
			continue;
		}
		s2cr = usb_read32(usb.smmu, USB_SMMU_S2CR(index));
		USB_LOG("audit smmu smr[%u]=%08x s2cr=%08x type=%u cb=%u",
		    index, smr, s2cr, (s2cr >> 16) & 3u, s2cr & 0xffu);
		found++;
	}
	USB_LOG("audit smmu sid120 matches=%u", found);
}

static void
usb_audit(void)
{
	int plug;
	int usbin;
	int apsd;
	int apsd_res;
	int typec;
	uint32_t clk;
	uint32_t efuse;
	uint32_t clamp;
	uint32_t eud;

	USB_LOG("audit start");
	usb_audit_gcc();
	usb_audit_dwc3();
	usb_audit_qusb2();
	clk = usb_read32(usb.gcc, USB_GCC_AHB2PHY_USB_CFG);
	if (j606f_usb_clk_enabled(clk)) {
		eud = usb_read32(usb.eud, 0);
	} else {
		eud = 0xffffffffu;
	}
	USB_LOG("audit pmi");
	(void)usb_pmi_read(&plug, &usbin, &apsd, &apsd_res, &typec);
	USB_LOG("audit pmi plug=%02x usbin=%02x apsd=%02x/%02x tc=%02x",
	    (unsigned)plug, (unsigned)usbin, (unsigned)apsd,
	    (unsigned)apsd_res, (unsigned)typec);
	if (usb.smmu != 0u) {
		usb_audit_smmu();
	}
	USB_LOG("audit aux eud=%08x", eud);
	USB_LOG("audit tcsr-clamp");
	clamp = usb_read32(usb.tcsr, USB_TCSR_CLAMP_OFF);
	USB_LOG("audit clamp=%08x", clamp);
	efuse = usb_read32(usb.efuse, USB_EFUSE_TUNE2_OFF);
	USB_LOG("audit efuse=%08x tune2_raw=%u", efuse,
	    (efuse >> 25) & 0xfu);
	USB_LOG("audit done");
}

static int
usb_branch_enable(uintptr_t gcc, uint32_t offset, int check_halt)
{
	uint32_t before = usb_read32(gcc, offset);
	uint32_t value;
	uint32_t i;

	if ((before & 1u) == 0u) {
		usb_write32(gcc, offset, before | 1u);
		if (check_halt) {
			for (i = 0; i < 250u; i++) {
				value = usb_read32(gcc, offset);
				if ((value & (1u << 31)) == 0u) {
					break;
				}
				IODelay(1);
			}
		} else {
			IODelay(10);
		}
		value = usb_read32(gcc, offset);
		USB_LOG("phy clk off=%x on %08x->%08x", offset, before,
		    value);
		before = value;
	}
	return j606f_usb_clk_enabled(before);
}

static void
usb_bcr_reset(uintptr_t gcc, uint32_t offset, const char *name)
{
	uint32_t asserted;
	uint32_t released;

	usb_write32(gcc, offset, 1u);
	IODelay(100);
	asserted = usb_read32(gcc, offset);
	usb_write32(gcc, offset, 0u);
	IODelay(100);
	released = usb_read32(gcc, offset);
	USB_LOG("phy bcr %s off=%x assert=%08x release=%08x", name, offset,
	    asserted, released);
}

static int
usb_stage_gcc_phy(void)
{
	static const struct {
		uint32_t offset;
		int check_halt;
	} clks[] = {
		{ USB_GCC_MASTER_CFG, 1 },
		{ USB_GCC_SLEEP_CFG, 1 },
		{ USB_GCC_MOCK_UTMI_CFG, 1 },
		{ USB_GCC_PHY_C0M_AUX_CFG, 1 },
		{ USB_GCC_PHY_PIPE_CFG, 0 },
		{ USB_GCC_SYS_NOC_CFG, 1 },
		{ USB_GCC_CFG_NOC_CFG, 1 },
		{ USB_GCC_AHB2PHY_USB_CFG, 1 },
		{ USB_GCC_CLKREF_CFG, 1 },
	};
	int plug;
	int usbin;
	int apsd;
	int apsd_res;
	int typec;
	uint32_t eud;
	uint32_t initseq;
	uint32_t efuse;
	uint32_t tune2;
	uint32_t i;
	uint32_t status;
	uint32_t locks = 0;

	USB_LOG("phy start");
	if (!usb_pmi_read(&plug, &usbin, &apsd, &apsd_res, &typec)) {
		USB_LOG("phy abort pmi-unavailable");
		return 0;
	}
	USB_LOG("phy pmi plug=%02x apsd=%02x/%02x tc=%02x",
	    (unsigned)plug, (unsigned)apsd, (unsigned)apsd_res,
	    (unsigned)typec);
	if ((plug & USB_PMI632_USBIN_PLUGIN) != 0 &&
	    (apsd & USB_PMI632_APSD_DONE) == 0u) {
		USB_LOG("phy abort apsd-busy plug=%02x apsd=%02x",
		    (unsigned)plug, (unsigned)apsd);
		return 0;
	}
	for (i = 0; i < sizeof(clks) / sizeof(clks[0]); i++) {
		if (!usb_branch_enable(usb.gcc, clks[i].offset,
		    clks[i].check_halt)) {
			USB_LOG("phy abort clk off=%x", clks[i].offset);
			return 0;
		}
	}
	usb_bcr_reset(usb.gcc, USB_GCC_BCR_AHB2PHY, "ahb2phy");
	usb_bcr_reset(usb.gcc, USB_GCC_BCR_USB30, "usb30");
	eud = usb_read32(usb.eud, 0);
	if (eud != 0u) {
		USB_LOG("phy abort eud=%08x", eud);
		return 0;
	}
	usb_write32(usb.tcsr, USB_TCSR_CLAMP_OFF, 0u);
	USB_LOG("phy clamp=%08x", usb_read32(usb.tcsr,
	    USB_TCSR_CLAMP_OFF));
	usb_bcr_reset(usb.gcc, USB_GCC_BCR_QUSB2, "qusb2");
	usb_write32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN,
	    USB_QUSB2_DISABLE);
	USB_LOG("phy pdown=%02x",
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN) & 0xffu);
	for (i = 0; i < sizeof(usb_qusb2_init_seq) /
	    sizeof(usb_qusb2_init_seq[0]); i++) {
		usb_write32(usb.qusb2, usb_qusb2_init_seq[i].offset,
		    usb_qusb2_init_seq[i].value);
	}
	initseq = usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE2) & 0xffu;
	efuse = usb_read32(usb.efuse, USB_EFUSE_TUNE2_OFF);
	tune2 = j606f_usb_qusb2_tune2(efuse,
	    J606F_USB_QUSB2_TUNE2_EFUSE_CORRECTION, (uint8_t)initseq);
	usb_write32(usb.qusb2, USB_QUSB2_PORT_TUNE2, tune2);
	USB_LOG("phy seq n=%u tune2 init=%02x efuse=%08x raw=%u final=%02x",
	    (unsigned)(sizeof(usb_qusb2_init_seq) /
	    sizeof(usb_qusb2_init_seq[0])), initseq, efuse,
	    (efuse >> 25) & 0xfu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE2) & 0xffu);
	usb_write32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN,
	    USB_QUSB2_ENABLE);
	IODelay(150);
	usb_write32(usb.qusb2, USB_QUSB2_PLL_TEST, USB_QUSB2_PLL_TEST_SE);
	IODelay(110);
	status = usb_read32(usb.qusb2, USB_QUSB2_PLL_STATUS) & 0xffu;
	if (status & USB_QUSB2_PLL_LOCK) {
		locks = 1;
	}
	USB_LOG("phy pll status=%02x lock=%u pdown=%02x", status, locks,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN) & 0xffu);
	if (!locks) {
		USB_LOG("phy abort pll-nolock");
		return 0;
	}
	USB_LOG("phy done");
	return 1;
}

static int
usb_gadget_prepare(void)
{
	uint32_t i;

	if (usb.gadget_ready) {
		return 1;
	}
	if (usb.ctrlbuf == 0) {
		usb.ctrlbuf = IOMallocContiguous(J606F_USB_CTRL_BUF_SIZE,
		    4096u, &usb.ctrlphys);
		usb.trbbuf = IOMallocContiguous(J606F_USB_TRB_NUM *
		    J606F_USB_TRB_STRIDE, 4096u, &usb.trbphys);
		usb.databuf = IOMallocContiguous(J606F_USB_DATA_SIZE,
		    4096u, &usb.dataphys);
		if (usb.ctrlbuf == 0 || usb.trbbuf == 0 ||
		    usb.databuf == 0 || usb.ctrlphys == 0 ||
		    usb.trbphys == 0 || usb.dataphys == 0) {
			USB_LOG("enum abort buffer alloc");
			return 0;
		}
		for (i = 0; i < J606F_USB_CTRL_BUF_SIZE; i++) {
			((volatile uint8_t *)usb.ctrlbuf)[i] = 0;
		}
		for (i = 0; i < J606F_USB_TRB_NUM * J606F_USB_TRB_STRIDE;
		    i++) {
			((volatile uint8_t *)usb.trbbuf)[i] = 0;
		}
		for (i = 0; i < J606F_USB_DATA_SIZE; i++) {
			((volatile uint8_t *)usb.databuf)[i] = 0;
		}
		FlushPoC_DcacheRegion((vm_offset_t)usb.databuf,
		    J606F_USB_DATA_SIZE);
	}
	j606f_usb_gadget_init(&usb.gadget, &usb_bus, usb.evbuf,
	    usb.evphys, USB_DWC3_EVENT_SIZE, usb.ctrlbuf, usb.ctrlphys,
	    usb.trbbuf, usb.trbphys, usb.databuf, usb.dataphys);
	if (j606f_usb_gadget_start(&usb.gadget) < 0) {
		USB_LOG("enum abort start");
		return 0;
	}
	usb_state_gadget = &usb.gadget;
	usb.gadget_ready = 1;
	USB_LOG("enum armed ctrl=%08x/%08x trb=%08x/%08x",
	    (unsigned)(usb.ctrlphys >> 32), (unsigned)usb.ctrlphys,
	    (unsigned)(usb.trbphys >> 32), (unsigned)usb.trbphys);
	return 1;
}

static int
usb_stage_dwc3(unsigned int mask)
{
	uint32_t reg;
	uint32_t dsts;
	uint32_t last = 0xffffffffu;
	uint32_t i;
	uint32_t seen_hs = 0;
	uint32_t loop;
	int enum_ok = 0;

	USB_LOG("dwc3 start");
	/* QSCRATCH: use the UTMI clock as PIPE clock (dwc3_qcom_select_utmi_clk). */
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_SEL | USB_SCRATCH_PIPE3_PHYSTATUS_SW);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS, 0u);
	USB_LOG("dwc3 qscratch general=%08x", reg);
	USB_STEP_DONE(1);
	/* VBUS override only when PMI632 reports USBIN plug and APSD done. */
	{
		int plug;
		int usbin;
		int apsd;
		int apsd_res;
		int typec;
		int pmi_ok;
		int vbus_ok;

		pmi_ok = usb_pmi_read(&plug, &usbin, &apsd, &apsd_res,
		    &typec);
		vbus_ok = pmi_ok &&
		    (plug & USB_PMI632_USBIN_PLUGIN) != 0 &&
		    (apsd & USB_PMI632_APSD_DONE) != 0;
		if (vbus_ok) {
			(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL, 0u,
			    USB_SCRATCH_LANE0_PWR_PRESENT);
			(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL, 0u,
			    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
			    USB_SCRATCH_SW_SESSVLD_SEL);
		} else {
			(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL,
			    USB_SCRATCH_LANE0_PWR_PRESENT, 0u);
			(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL,
			    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
			    USB_SCRATCH_SW_SESSVLD_SEL, 0u);
		}
		USB_LOG("dwc3 vbus=%d plug=%02x apsd=%02x hs=%08x ss=%08x",
		    vbus_ok, (unsigned)plug, (unsigned)apsd,
		    usb_read32(usb.qs, USB_SCRATCH_HS_PHY_CTRL),
		    usb_read32(usb.qs, USB_SCRATCH_SS_PHY_CTRL));
	}
	USB_STEP_DONE(2);
	reg = usb_read32(usb.dwc3, USB_DWC3_GSNPSID);
	USB_LOG("dwc3 id=%08x", reg);
	if ((reg & 0xffff0000u) != 0x55330000u) {
		USB_LOG("dwc3 abort bad-id");
		return 0;
	}
	USB_STEP_DONE(3);
	if (usb.evbuf == 0) {
		usb.evbuf = IOMallocContiguous(USB_DWC3_EVENT_SIZE, 4096u,
		    &usb.evphys);
		if (usb.evbuf == 0 || usb.evphys == 0) {
			USB_LOG("dwc3 abort event-buffer alloc");
			return 0;
		}
		for (i = 0; i < USB_DWC3_EVENT_SIZE; i++) {
			((volatile uint8_t *)usb.evbuf)[i] = 0;
		}
		/* Clean the zeroing stores before the controller owns it. */
		FlushPoC_DcacheRegion((vm_offset_t)usb.evbuf,
		    USB_DWC3_EVENT_SIZE);
	}
	USB_LOG("dwc3 evbuf=%p phys=%08x/%08x", usb.evbuf,
	    (unsigned)(usb.evphys >> 32),
	    (unsigned)(usb.evphys & 0xffffffffu));
	USB_STEP_DONE(4);
	/* Context-bank register dumps hang this board's SoC (the gta4l Gen 89
	 * dump is not safe here); only global SMMU fault registers are read. */
	USB_STEP_DONE(5);
	/* Core soft reset (device side). */
	(void)usb_rmw(usb.dwc3, USB_DWC3_DCTL, 0u, USB_DWC3_DCTL_CSFTRST);
	loop = 0;
	for (i = 0; i < 1000u; i++) {
		reg = usb_read32(usb.dwc3, USB_DWC3_DCTL);
		if ((reg & USB_DWC3_DCTL_CSFTRST) == 0u) {
			loop = 1;
			break;
		}
		IODelay(1);
	}
	USB_LOG("dwc3 reset dctl=%08x ok=%u", reg, loop);
	if (!loop) {
		USB_LOG("dwc3 abort reset-timeout");
		return 0;
	}
	USB_STEP_DONE(6);
	/* UTMI 8-bit PHY interface, HS reference clock scheme. */
	reg = usb_rmw(usb.dwc3, USB_DWC3_GUSB2PHYCFG,
	    USB_DWC3_GUSB2PHYCFG_SUSPHY |
	    USB_DWC3_GUSB2PHYCFG_ENBLSLPM |
	    USB_DWC3_GUSB2PHYCFG_ULPI_UTMI |
	    USB_DWC3_GUSB2PHYCFG_PHYIF_MASK |
	    USB_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK,
	    USB_DWC3_GUSB2PHYCFG_UTMI8_TRDTIM);
	USB_LOG("dwc3 g2cfg=%08x", reg);
	reg = usb_rmw(usb.dwc3, USB_DWC3_GCTL,
	    USB_DWC3_GCTL_PRTCAP_MASK, USB_DWC3_GCTL_PRTCAP_DEVICE);
	USB_LOG("dwc3 gctl=%08x", reg);
	USB_STEP_DONE(7);
	usb_write32(usb.dwc3, USB_DWC3_GEVNTADRLO,
	    (uint32_t)(usb.evphys & 0xffffffffu));
	usb_write32(usb.dwc3, USB_DWC3_GEVNTADRHI,
	    (uint32_t)(usb.evphys >> 32));
	usb_write32(usb.dwc3, USB_DWC3_GEVNTSIZ, USB_DWC3_EVENT_SIZE);
	reg = usb_read32(usb.dwc3, USB_DWC3_GEVNTCOUNT);
	usb_write32(usb.dwc3, USB_DWC3_GEVNTCOUNT, reg);
	reg = usb_rmw(usb.dwc3, USB_DWC3_DCFG,
	    USB_DWC3_DCFG_SPEED_MASK | USB_DWC3_DCFG_DEVADDR_MASK, 0u);
	USB_LOG("dwc3 dcfg=%08x gevt=%08x/%08x siz=%08x", reg,
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRLO),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRHI),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTSIZ));
	USB_STEP_DONE(8);
	if ((mask & J606F_USB_STAGE_ENUM) != 0u) {
		enum_ok = usb_gadget_prepare();
	}
	USB_STEP_DONE(9);
	/* Start the device controller (DCTL.RunStop=1). */
	reg = usb_read32(usb.dwc3, USB_DWC3_DCTL);
	reg &= ~USB_DWC3_DCTL_KEEP_CONNECT;
	reg |= USB_DWC3_DCTL_RUN_STOP;
	usb_write32(usb.dwc3, USB_DWC3_DCTL, reg);
	loop = 0;
	for (i = 0; i < 2000u; i++) {
		dsts = usb_read32(usb.dwc3, USB_DWC3_DSTS);
		if ((dsts & USB_DWC3_DSTS_DEVCTRLHLT) == 0u) {
			loop = 1;
			break;
		}
		IODelay(1);
	}
	USB_LOG("dwc3 run dctl=%08x dsts=%08x halt=%u",
	    usb_read32(usb.dwc3, USB_DWC3_DCTL),
	    usb_read32(usb.dwc3, USB_DWC3_DSTS), loop);
	USB_STEP_DONE(10);
	for (i = 0; i < 1500u; i++) {
		dsts = usb_read32(usb.dwc3, USB_DWC3_DSTS);
		if (dsts != last) {
			USB_LOG("dwc3 dsts=%08x speed=%u link=%u", dsts,
			    j606f_usb_dsts_speed(dsts),
			    j606f_usb_dsts_link(dsts));
			last = dsts;
		}
		if (j606f_usb_dsts_is_hs(dsts)) {
			seen_hs = 1;
			break;
		}
		IOSleep(2);
	}
	USB_LOG("dwc3 done hs=%u dsts=%08x", seen_hs,
	    usb_read32(usb.dwc3, USB_DWC3_DSTS));
	USB_STEP_DONE(11);
	if (usb.smmu != 0u) {
		uint32_t evcnt = usb_read32(usb.dwc3, USB_DWC3_GEVNTCOUNT);
		volatile uint32_t *ev = usb.evbuf;

		USB_LOG("dwc3 evcnt=%08x", evcnt);
		USB_LOG("dwc3 ev0=%08x %08x %08x %08x", ev[0], ev[1],
		    ev[2], ev[3]);
		USB_LOG("dwc3 smmu gfsr=%08x gfsynr0=%08x",
		    usb_read32(usb.smmu, USB_SMMU_GFSR),
		    usb_read32(usb.smmu, USB_SMMU_GFSYNR0));
	}
	USB_STEP_DONE(12);
	if (enum_ok) {
		USB_LOG("enum poll start state=%u", usb.gadget.state);
		for (;;) {
			(void)j606f_usb_gadget_poll(&usb.gadget);
			if (usb.gadget.reboot_requested != 0u) {
				usb.gadget.reboot_requested = 0;
				USB_LOG("enum command reboot.recovery");
				(void)j606f_reset_recovery();
				USB_LOG("enum reboot returned");
			}
			if (usb.gadget.fastboot_requested != 0u) {
				usb.gadget.fastboot_requested = 0;
				USB_LOG("enum command reboot.fastboot");
				(void)j606f_reset_fastboot();
				USB_LOG("enum reboot.fastboot returned");
			}
			if (usb.gadget.pon_requested != 0u) {
				usb.gadget.pon_requested = 0;
				USB_LOG("enum command pon");
				if (j606f_pon_restart_bootloader != 0) {
					USB_LOG("enum pon rc=%d",
					    j606f_pon_restart_bootloader());
				}
			}
			if (usb.gadget.pon_read_requested != 0u) {
				usb.gadget.pon_read_requested = 0;
				USB_LOG("enum command ponr");
				if (j606f_pon_read_spare != 0) {
					USB_LOG("enum ponr spare=%d",
					    j606f_pon_read_spare());
				}
			}
			if (usb.gadget.bootinfo_requested != 0u) {
				usb.gadget.bootinfo_requested = 0;
				USB_LOG("enum command bootinfo");
				if (j606f_ufs_boot_locate != 0) {
					USB_LOG("enum bootinfo rc=%d",
					    j606f_ufs_boot_locate());
				}
				if (j606f_ufs_boot_diag != 0) {
					j606f_ufs_boot_diag(usb_boot_diag,
					    sizeof usb_boot_diag);
				}
			}
			if (usb.gadget.state_requested != 0u &&
			    usb.gadget.config != 0u) {
				char state[1024];
				unsigned state_len = usb_bus_state(0, state,
				    sizeof(state));
				if (state_len != 0u &&
				    j606f_usb_gadget_send(&usb.gadget, state,
				    state_len) == 0) {
					usb.gadget.state_requested = 0;
				}
			}
			IOSleep(1);
		}
	}
	return seen_hs;
}

/* U4 native Apple USB stack hardware helpers.  The PHY stage has already
 * reset QUSB2/GCC; this finishes the QSCRATCH UTMI/VBUS select and checks
 * the DWC3 core ID so Gta4lUsbDevice can program the core itself. */
int j606f_usb_u4_hw_prepare(void);
uint32_t j606f_usb_u4_read32(uint32_t offset);
void j606f_usb_u4_write32(uint32_t offset, uint32_t value);
void j606f_usb_u4_flush(void *addr, uint32_t length);

int
j606f_usb_u4_hw_prepare(void)
{
	uint32_t reg;
	int plug;
	int usbin;
	int apsd;
	int apsd_res;
	int typec;
	int pmi_ok;
	int vbus_ok;

	if (usb.dwc3 == 0u || usb.qs == 0u) {
		return 0;
	}
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_SEL | USB_SCRATCH_PIPE3_PHYSTATUS_SW);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS, 0u);
	pmi_ok = usb_pmi_read(&plug, &usbin, &apsd, &apsd_res, &typec);
	vbus_ok = pmi_ok &&
	    (plug & USB_PMI632_USBIN_PLUGIN) != 0 &&
	    (apsd & USB_PMI632_APSD_DONE) != 0;
	if (vbus_ok) {
		(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL, 0u,
		    USB_SCRATCH_LANE0_PWR_PRESENT);
		(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL, 0u,
		    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
		    USB_SCRATCH_SW_SESSVLD_SEL);
	} else {
		(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL,
		    USB_SCRATCH_LANE0_PWR_PRESENT, 0u);
		(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL,
		    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
		    USB_SCRATCH_SW_SESSVLD_SEL, 0u);
	}
	reg = usb_read32(usb.dwc3, USB_DWC3_GSNPSID);
	USB_LOG("u4 hw prepare general=%08x vbus=%d id=%08x", 
	    usb_read32(usb.qs, USB_QSCRATCH_GENERAL_CFG), vbus_ok, reg);
	return (reg & 0xffff0000u) == 0x55330000u;
}

uint32_t
j606f_usb_u4_read32(uint32_t offset)
{
	return usb_read32(usb.dwc3, offset);
}

void
j606f_usb_u4_write32(uint32_t offset, uint32_t value)
{
	usb_write32(usb.dwc3, offset, value);
}

void
j606f_usb_u4_flush(void *addr, uint32_t length)
{
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)addr, length);
}


static void
j606f_psci_reset(void)
{
	register uint64_t x0 __asm__("x0") = 0x84000009ull;
	register uint64_t x1 __asm__("x1") = 0;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;

	__asm__ volatile("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	    :
	    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
	    "x13", "x14", "x15", "x16", "x17", "memory");
	for (;;) {
		__asm__ volatile("wfi");
	}
}

/* 0 = plain PSCI reset, 1 = fastboot request via the PM6125 PON warm-reset
 * reason (PON_SOFT_RB_SPARE 0x8f = 0x2 << 1). XBL ResetRuntimeDxe reads that
 * spare (byte >> 1) and ABL LinuxLoader maps BootReason 2 to FASTBOOT_MODE.
 * 2 = restart-reason recovery (0x77665502). Selected by the j606f-usb-reboot
 * boot argument so the host can return the board to the stock fastboot path
 * without the physical Power+Volume-Down chord. */
#define USB_IMEM_BASE 0x0c125000u
#define USB_IMEM_SIZE 0x00001000u
#define USB_IMEM_RESTART_OFF 0x65cu
#define USB_RESTART_RECOVERY 0x77665502u
static int usb_reboot_mode;

static int
j606f_reset_fastboot(void)
{
	int rc = -1;

	if (j606f_pon_restart_bootloader != 0) {
		rc = j606f_pon_restart_bootloader();
		USB_LOG("fastboot pon rc=%d", rc);
	}
	if (rc == 0) {
		IOSleep(200);
		j606f_psci_reset();
	}
	return rc;
}

static int
j606f_reset_recovery(void)
{
	uint32_t reason = 0;

	if (usb_reboot_mode == 1) {
		return j606f_reset_fastboot();
	} else if (usb_reboot_mode == 2) {
		reason = USB_RESTART_RECOVERY;
	}
	USB_LOG("psci system reset requested mode=%d reason=%08x",
	    usb_reboot_mode, reason);
	if (reason != 0u) {
		uintptr_t imem = (uintptr_t)ml_io_map(USB_IMEM_BASE,
		    USB_IMEM_SIZE);
		if (imem != 0u) {
			usb_write32(imem, USB_IMEM_RESTART_OFF, reason);
			__asm__ volatile("dsb sy" ::: "memory");
			USB_LOG("imem restart=%08x",
			    usb_read32(imem, USB_IMEM_RESTART_OFF));
		} else {
			USB_LOG("imem map fail");
		}
	}
	j606f_psci_reset();
	return 0;
}

static void
usb_return_thread(void *arg, wait_result_t wait_result)
{
	uintptr_t seconds = (uintptr_t)arg;

	(void)wait_result;
	IOSleep((unsigned)seconds * 1000u);
	USB_LOG("auto return after %u s", (unsigned)seconds);
	(void)j606f_reset_recovery();
	USB_LOG("auto return returned");
	thread_terminate(current_thread());
}

static void
usb_thread(void *arg, wait_result_t wait_result)
{
	int mask = (int)(uintptr_t)arg;
	int phy_ok = 0;
	unsigned return_seconds = 0;

	(void)wait_result;
	IOSleep(8000);
	USB_LOG("start mask=0x%x", (unsigned)mask);
	/* Auto-return is a diagnostic control: absent means stay in UniXNU. */
	(void)PE_parse_boot_argn("j606f-usb-return", &return_seconds,
	    sizeof(return_seconds));
	usb_step_limit = 99;
	(void)PE_parse_boot_argn("j606f-usb-step", &usb_step_limit,
	    sizeof(usb_step_limit));
	usb_reboot_mode = 0;
	(void)PE_parse_boot_argn("j606f-usb-reboot", &usb_reboot_mode,
	    sizeof(usb_reboot_mode));
	USB_LOG("step limit=%d reboot mode=%d", usb_step_limit,
	    usb_reboot_mode);
	if (return_seconds != 0u) {
		thread_t return_thread = 0;

		USB_LOG("auto return armed %u s", return_seconds);
		if (kernel_thread_start(usb_return_thread,
		    (void *)(uintptr_t)return_seconds, &return_thread) ==
		    KERN_SUCCESS) {
			thread_deallocate(return_thread);
		}
	}
	if (!usb_map(&usb.gcc, USB_GCC_BASE, USB_GCC_SIZE, "gcc") ||
	    !usb_map(&usb.qusb2, USB_QUSB2_BASE, USB_QUSB2_SIZE, "qusb2") ||
	    !usb_map(&usb.eud, USB_EUD_BASE, 0x1000u, "eud") ||
	    !usb_map(&usb.tcsr, USB_TCSR_CLAMP_BASE, USB_TCSR_CLAMP_SIZE,
	    "tcsr") ||
	    !usb_map(&usb.efuse, USB_EFUSE_BASE, USB_EFUSE_SIZE, "efuse") ||
	    !usb_map(&usb.dwc3, USB_DWC3_BASE, USB_DWC3_SIZE, "dwc3") ||
	    !usb_map(&usb.qs, USB_QSCRATCH_BASE, USB_QSCRATCH_SIZE, "qs")) {
		USB_LOG("done map-fail");
		thread_terminate(current_thread());
	}
	(void)usb_map(&usb.smmu, USB_SMMU_BASE, USB_SMMU_SIZE, "smmu");
	if (mask & J606F_USB_STAGE_AUDIT) {
		usb_audit();
	}
	if (mask & J606F_USB_STAGE_PHY) {
		phy_ok = usb_stage_gcc_phy();
	}
	if (mask & J606F_USB_STAGE_NATIVE) {
		USB_LOG("native stage not built in this archive");
	}
	if (mask & J606F_USB_STAGE_DWC3) {
		if ((mask & J606F_USB_STAGE_PHY) && !phy_ok) {
			USB_LOG("dwc3 skip phy-fail");
		} else {
			(void)usb_stage_dwc3(mask);
		}
	}
	USB_LOG("done mask=0x%x", (unsigned)mask);
	thread_terminate(current_thread());
}

void
j606f_usb_start(void)
{
	int mask = (int)(J606F_USB_STAGE_AUDIT | J606F_USB_STAGE_PHY |
	    J606F_USB_STAGE_DWC3 | J606F_USB_STAGE_ENUM);
	thread_t thread;

	if (usb_started) {
		return;
	}
	if (PE_parse_boot_argn(J606F_USB_ARG, &mask, sizeof(mask)) &&
	    mask <= 0) {
		return;
	}
	usb_started = 1;
	mask &= (int)J606F_USB_STAGE_ALL;
	if (kernel_thread_start(usb_thread, (void *)(uintptr_t)mask,
	    &thread) != KERN_SUCCESS) {
		kprintf("J606F-USB thread=0\n");
		j606f_log_flush_now();
		return;
	}
	thread_deallocate(thread);
}
