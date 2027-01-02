// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * j606f hardware buttons: PM6125 PON (power, volume down via resin) and
 * PM6125 GPIO5 (volume up, active low), read through the SPMI observer.
 *
 * Port of the gta4l Gta4lHandoffAudit PM6125 button poll to the j606f
 * stock DT: kpdpwr -> pon_1, resin -> pon_2, vol_up -> gpio-keys on
 * pm6125_gpios 5 (ACTIVE_LOW).  Only SPMI observer reads are performed; the
 * command word is the single store.  The debounced poll thread starts when
 * NativeHidInput installs its report-2 sink and calls the sink on every
 * change of the pressed set with the HID button mask (0x2 power, 0x4 volume
 * up, 0x8 volume down).
 *
 * Boot argument j606f-buttons=0 disables the poll; the default enables it.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/debug.h>
#include <kern/thread.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern int snprintf(char *buffer, size_t size, const char *format, ...);
extern kern_return_t kernel_thread_start(thread_continue_t continuation,
    void *parameter, thread_t *new_thread);
extern void thread_deallocate(thread_t thread);
extern void thread_terminate(thread_t thread) __attribute__((noreturn));

#define JB_SPMI_CORE_BASE 0x01c40000u
#define JB_SPMI_CORE_SIZE 0x00003000u
#define JB_SPMI_CNFG_BASE 0x01c0a000u
#define JB_SPMI_CNFG_SIZE 0x00001000u
#define JB_SPMI_OBS_BASE 0x03e00000u
#define JB_SPMI_OBS_SIZE 0x00100000u
#define JB_SPMI_VERSION 0x0000u
#define JB_SPMI_FEATURES 0x0004u
#define JB_SPMI_MAP_V5 0x0900u
#define JB_SPMI_MAP_V7 0x2000u
#define JB_SPMI_APID_MAX 1024u
#define JB_SPMI_OBS_CMD 0x00u
#define JB_SPMI_OBS_STATUS 0x08u
#define JB_SPMI_OBS_RDATA0 0x18u
#define JB_SPMI_STATUS_DONE (1u << 0)
#define JB_SPMI_STATUS_ERRORS 0x0eu
#define JB_SPMI_CMD_READ 15u
#define JB_SPMI_CMD_WRITE 14u
#define JB_SPMI_CH_CMD 0x00u
#define JB_SPMI_CH_CONFIG 0x04u
#define JB_SPMI_CH_STATUS 0x08u
#define JB_SPMI_CH_WDATA0 0x10u
#define JB_SPMI_CH_OWNER_MASK 0x7u
#define JB_SPMI_POLL_LIMIT 10000u
/* SPMI PMIC arbiter "chnls" window (write/direct channel region): v5 uses
 * 0x10000 per APID, v7 uses 0x1000 per APID (DT reg-names "chnls"). */
#define JB_SPMI_RW_BASE 0x01e00000u

/* PM6125 status bytes (peripheral<<8 | register). */
#define JB_PM6125_PON_STATUS 0x0810u
#define JB_PM6125_GPIO5_STATUS 0xc410u
#define JB_PM6125_PON_PPID 0x08u
/* PM6125 PON (DT qcom,store-hard-reset-reason): warm-reset reason spare.
 * Mainline qcom-pon "qcom,pm8998-pon" = gen2, shift 1; pm6125.dtsi has
 * mode-bootloader = <0x2>, so the field is (0x2 << 1). */
#define JB_PON_SOFT_RB_SPARE 0x8fu
#define JB_PON_REASON_SHIFT 1u
#define JB_PON_REASON_MASK (0xfeu)
#define JB_PON_REASON_BOOTLOADER 0x2u

#define JB_BTN_ARG "j606f-buttons"
#define JB_BTN_POLL_MS 20u
#define JB_BTN_POWER (1u << 0)
#define JB_BTN_VOLDOWN (1u << 1)
#define JB_BTN_VOLUP (1u << 2)
#define JB_BTN_ERROR 0x80000000u
#define JB_BTN_HID_POWER (1u << 1)
#define JB_BTN_HID_VOLUP (1u << 2)
#define JB_BTN_HID_VOLDOWN (1u << 3)

typedef void (*jb_buttons_callback)(uint32_t mask);
volatile uint32_t j606f_buttons_state[8];

struct jb_spmi {
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uintptr_t rw;
	uint32_t rw_apid;
	uint32_t map_offset;
	uint32_t stride;
	uint32_t count;
	uint16_t map[4096];
	int ready;
};

static struct jb_spmi jb_spmi;
static int jb_btn_launched;
static jb_buttons_callback jb_btn_callback;
static int jb_btn_last_pon;
static int jb_btn_last_gpio;
/* [0] soft_rb_spare before, [1] value written, [2] write rc, [3] readback,
 * [4] PON APID, [5] PON APID owner EE */
volatile uint32_t j606f_pon_state[6];

/* Serialises SPMI observer/RW channel use between the button poll thread
 * and the USB console thread (repeated reads/one write would otherwise
 * share the per-APID channel state machine). */
extern void *IOLockAlloc(void);
extern void IOLockLock(void *lock);
extern void IOLockUnlock(void *lock);
static void *jb_spmi_lock;

static uint32_t
jb_rd32(uintptr_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void
jb_wr32(uintptr_t base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
}

static int
jb_spmi_open(void)
{
	uintptr_t core, cnfg, obs;
	uint32_t version, apid, i;

	if (jb_spmi.ready) {
		return 1;
	}
	core = ml_io_map(JB_SPMI_CORE_BASE, JB_SPMI_CORE_SIZE);
	cnfg = ml_io_map(JB_SPMI_CNFG_BASE, JB_SPMI_CNFG_SIZE);
	obs = ml_io_map(JB_SPMI_OBS_BASE, JB_SPMI_OBS_SIZE);
	if (core == 0u || cnfg == 0u || obs == 0u) {
		return 0;
	}
	jb_spmi.core = core;
	jb_spmi.cnfg = cnfg;
	jb_spmi.obs = obs;
	if (jb_spmi_lock == 0) {
		jb_spmi_lock = IOLockAlloc();
		if (jb_spmi_lock == 0) {
			return 0;
		}
	}
	version = jb_rd32(core, JB_SPMI_VERSION);
	if (version >= 0x50000000u && version < 0x70000000u) {
		jb_spmi.map_offset = JB_SPMI_MAP_V5;
		jb_spmi.stride = 0x80u;
	} else if (version >= 0x70000000u && version < 0x80000000u) {
		jb_spmi.map_offset = JB_SPMI_MAP_V7;
		jb_spmi.stride = 0x20u;
	} else {
		return 0;
	}
	jb_spmi.count = jb_rd32(core, JB_SPMI_FEATURES) & 0x7ffu;
	if (jb_spmi.count > JB_SPMI_APID_MAX) {
		jb_spmi.count = JB_SPMI_APID_MAX;
	}
	for (i = 0; i < 4096u; i++) {
		jb_spmi.map[i] = 0xffffu;
	}
	/* A PPID can have several APIDs (one per EE).  Writing through a
	 * channel owned by another EE is a hardware access violation, so
	 * first record the APID whose owner (cnfg + 4*apid) is our EE 0,
	 * then fall back to any mapping for PPIDs we do not own. */
	for (uint32_t pass = 0; pass < 2u; pass++) {
		for (apid = 0; apid < jb_spmi.count; apid++) {
			uint32_t value = jb_rd32(core,
			    jb_spmi.map_offset + 4u * apid);
			uint32_t ppid;

			if (value == 0u) {
				continue;
			}
			ppid = (value >> 8) & 0xfffu;
			if (jb_spmi.map[ppid] != 0xffffu) {
				continue;
			}
			if (pass == 0u &&
			    (jb_rd32(cnfg, 4u * apid) &
			    JB_SPMI_CH_OWNER_MASK) != 0u) {
				continue;
			}
			jb_spmi.map[ppid] = (uint16_t)apid;
		}
	}
	{
		uint16_t a = jb_spmi.map[JB_PM6125_PON_PPID];

		if (a != 0xffffu) {
			j606f_pon_state[4] = (uint32_t)a;
			j606f_pon_state[5] = jb_rd32(cnfg, 4u * a) &
			    JB_SPMI_CH_OWNER_MASK;
		}
	}
	jb_spmi.ready = 1;
	return 1;
}

static int
jb_spmi_read8(uint32_t ppid, uint32_t offset)
{
	uint16_t apid;
	uintptr_t channel;
	uint32_t command, status = 0, i;

	if (!jb_spmi.ready) {
		return -1;
	}
	apid = jb_spmi.map[ppid & 0xfffu];
	if (apid == 0xffffu) {
		return -1;
	}
	channel = jb_spmi.obs + jb_spmi.stride * (uint32_t)apid;
	if (jb_spmi_lock != 0) {
		IOLockLock(jb_spmi_lock);
	}
	command = (JB_SPMI_CMD_READ << 27) | ((offset & 0xffu) << 4);
	jb_wr32(channel, JB_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < JB_SPMI_POLL_LIMIT; i++) {
		status = jb_rd32(channel, JB_SPMI_OBS_STATUS);
		if (status & JB_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & JB_SPMI_STATUS_DONE) == 0u) {
		if (jb_spmi_lock != 0) {
			IOLockUnlock(jb_spmi_lock);
		}
		return -2;
	}
	if (status & JB_SPMI_STATUS_ERRORS) {
		if (jb_spmi_lock != 0) {
			IOLockUnlock(jb_spmi_lock);
		}
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	{
		int value = (int)(jb_rd32(channel, JB_SPMI_OBS_RDATA0) & 0xffu);

		if (jb_spmi_lock != 0) {
			IOLockUnlock(jb_spmi_lock);
		}
		return value;
	}
}

/* Single-byte SPMI register write through the arbiter's channel ("chnls")
 * window with opcode 14 (PMIC_ARB_OP_WRITE): byte in WDATA0, then CMD. */
static int
jb_spmi_write8(uint32_t ppid, uint32_t offset, uint32_t value)
{
	uint16_t apid;
	uintptr_t channel;
	uint32_t command, status = 0, i, stride;
	uintptr_t phys;

	if (!jb_spmi.ready) {
		return -1;
	}
	apid = jb_spmi.map[ppid & 0xfffu];
	if (apid == 0xffffu) {
		return -1;
	}
	/* v5: 0x10000 per APID, v7: 0x1000 per APID (page aligned). */
	stride = (jb_spmi.map_offset == JB_SPMI_MAP_V5) ? 0x10000u : 0x1000u;
	phys = JB_SPMI_RW_BASE + stride * (uint32_t)apid;
	if (jb_spmi.rw == 0u || jb_spmi.rw_apid != (uint32_t)apid) {
		channel = ml_io_map(phys, 0x1000u);
		if (channel == 0u) {
			return -4;
		}
		jb_spmi.rw = channel;
		jb_spmi.rw_apid = (uint32_t)apid;
	}
	channel = jb_spmi.rw;
	if (jb_spmi_lock != 0) {
		IOLockLock(jb_spmi_lock);
	}
	/* CONFIG = 0 disables IRQ mode on the channel, as U-Boot's spmi-msm
	 * does before every write; a channel left in IRQ mode by the
	 * bootloader must not be driven with a polled command. */
	jb_wr32(channel, JB_SPMI_CH_CONFIG, 0u);
	jb_wr32(channel, JB_SPMI_CH_WDATA0, value & 0xffu);
	command = (JB_SPMI_CMD_WRITE << 27) | ((offset & 0xffu) << 4);
	jb_wr32(channel, JB_SPMI_CH_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < JB_SPMI_POLL_LIMIT; i++) {
		status = jb_rd32(channel, JB_SPMI_CH_STATUS);
		if (status & JB_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if (jb_spmi_lock != 0) {
		IOLockUnlock(jb_spmi_lock);
	}
	if ((status & JB_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & JB_SPMI_STATUS_ERRORS) {
		return -3;
	}
	return 0;
}

/* Read-only probe of the PON warm-reset spare byte.  It also runs
 * jb_spmi_open() so the state line reports the PON APID and its owner
 * (pa=) before any write is attempted. */
int
j606f_pon_read_spare(void)
{
	int value;

	if (!jb_spmi.ready) {
		if (!jb_spmi_open()) {
			return -1;
		}
	}
	value = jb_spmi_read8(JB_PM6125_PON_PPID, JB_PON_SOFT_RB_SPARE);
	j606f_pon_state[0] = (uint32_t)value;
	return value;
}

/* Store the bootloader restart reason in the PM6125 PON warm-reset spare
 * (register 0x8f) so the stock ABL re-enters fastboot on the next reset.
 * Mirrors mainline qcom-pon (pm8998/gen2, shift 1) + pm6125.dtsi
 * mode-bootloader = <0x2>: bits 7:1 = 0x2 << 1, bit 0 preserved. */
int
j606f_pon_restart_bootloader(void)
{
	int old = -1, rc;

	if (!jb_spmi.ready) {
		if (!jb_spmi_open()) {
			j606f_pon_state[2] = 0x80000001u;
			return -1;
		}
	}
	old = jb_spmi_read8(JB_PM6125_PON_PPID, JB_PON_SOFT_RB_SPARE);
	if (old < 0) {
		j606f_pon_state[0] = (uint32_t)old;
		j606f_pon_state[2] = 0x80000002u;
		return -2;
	}
	uint32_t value = ((uint32_t)old & ~JB_PON_REASON_MASK) |
	    (JB_PON_REASON_BOOTLOADER << JB_PON_REASON_SHIFT);
	rc = jb_spmi_write8(JB_PM6125_PON_PPID, JB_PON_SOFT_RB_SPARE, value);
	j606f_pon_state[0] = (uint32_t)old;
	j606f_pon_state[1] = value;
	j606f_pon_state[2] = (uint32_t)rc;
	j606f_pon_state[3] = 0xffffffffu;
	if (rc == 0) {
		int rb = jb_spmi_read8(JB_PM6125_PON_PPID,
		    JB_PON_SOFT_RB_SPARE);
		j606f_pon_state[3] = (rb < 0) ? 0xffffffffu :
		    (uint32_t)rb;
		if (rb < 0 || (uint32_t)rb != value) {
			rc = -7;
			j606f_pon_state[2] = (uint32_t)rc;
		}
	}
	return rc;
}

static uint32_t
jb_buttons_sample(void)
{
	int pon = jb_spmi_read8(JB_PM6125_PON_STATUS >> 8,
	    JB_PM6125_PON_STATUS & 0xffu);
	int gpio = jb_spmi_read8(JB_PM6125_GPIO5_STATUS >> 8,
	    JB_PM6125_GPIO5_STATUS & 0xffu);
	uint32_t pressed = 0;

	jb_btn_last_pon = pon;
	jb_btn_last_gpio = gpio;
	if (pon < 0 || gpio < 0) {
		return JB_BTN_ERROR;
	}
	if (pon & 0x01) {
		pressed |= JB_BTN_POWER;
	}
	if (pon & 0x02) {
		pressed |= JB_BTN_VOLDOWN;
	}
	if ((gpio & 0x01) == 0) {
		pressed |= JB_BTN_VOLUP;
	}
	return pressed;
}

static uint32_t
jb_buttons_hid_mask(uint32_t pressed)
{
	uint32_t mask = 0;

	if (pressed & JB_BTN_POWER) {
		mask |= JB_BTN_HID_POWER;
	}
	if (pressed & JB_BTN_VOLUP) {
		mask |= JB_BTN_HID_VOLUP;
	}
	if (pressed & JB_BTN_VOLDOWN) {
		mask |= JB_BTN_HID_VOLDOWN;
	}
	return mask;
}

static void
jb_buttons_thread(void *arg, wait_result_t result)
{
	uint32_t candidate = 0, stable = 0, last = 0;
	(void)arg;
	(void)result;

	if (!jb_spmi_open()) {
		j606f_buttons_state[1] = 1;
		goto out;
	}
	j606f_buttons_state[0] = 1;
	for (;;) {
		uint32_t sample = jb_buttons_sample();

		if (sample == JB_BTN_ERROR) {
			j606f_buttons_state[1] = j606f_buttons_state[1] + 1;
			IOSleep(JB_BTN_POLL_MS);
			continue;
		}
		if (sample == candidate) {
			if (stable < 2u) {
				stable++;
			}
		} else {
			candidate = sample;
			stable = 1u;
		}
		if (stable >= 2u && candidate != last) {
			uint32_t mask = jb_buttons_hid_mask(candidate);

			last = candidate;
			j606f_buttons_state[2] = mask;
			j606f_buttons_state[3] = j606f_buttons_state[3] + 1u;
			j606f_buttons_state[4] = (uint32_t)jb_btn_last_pon;
			j606f_buttons_state[5] = (uint32_t)jb_btn_last_gpio;
			if (jb_btn_callback != 0) {
				jb_btn_callback(mask);
			}
		}
		IOSleep(JB_BTN_POLL_MS);
	}
out:
	j606f_buttons_state[7] = 1u;
	thread_terminate(current_thread());
}

int
j606f_buttons_start(jb_buttons_callback callback)
{
	int enabled = 1;
	thread_t thread = NULL;

	if (PE_parse_boot_argn(JB_BTN_ARG, &enabled, sizeof(enabled)) &&
	    enabled == 0) {
		return 0;
	}
	if (jb_btn_launched) {
		jb_btn_callback = callback;
		return 1;
	}
	jb_btn_callback = callback;
	jb_btn_launched = 1;
	if (kernel_thread_start(jb_buttons_thread, NULL, &thread) !=
	    KERN_SUCCESS) {
		j606f_buttons_state[1] = 9;
		return 0;
	}
	thread_deallocate(thread);
	return 1;
}

unsigned
j606f_buttons_diag(char *out, unsigned cap)
{
	if (out == 0 || cap < 24u) {
		return 0u;
	}
	if (!jb_btn_launched && !jb_spmi.ready &&
	    j606f_pon_state[0] == 0u &&
	    j606f_pon_state[1] == 0u && j606f_pon_state[2] == 0u &&
	    j606f_pon_state[3] == 0u && j606f_pon_state[4] == 0u) {
		out[0] = 0;
		return 0u;
	}
	return (unsigned)snprintf(out, cap,
	    "bt=%u/%u/%x/%u pon=%x/%x/%x/%x pa=%x/%x",
	    j606f_buttons_state[0], j606f_buttons_state[1],
	    j606f_buttons_state[2], j606f_buttons_state[3],
	    j606f_pon_state[0], j606f_pon_state[1],
	    j606f_pon_state[2], j606f_pon_state[3],
	    j606f_pon_state[4], j606f_pon_state[5]);
}
