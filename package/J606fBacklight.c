// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * j606f panel backlight: DSI0 DCS 0x51 (brightness) long write.
 *
 * The panel (nt36523w boe 2k, stock DT: bl-pmic-control-type = bl_ctrl_dcs,
 * bl-min-level = 1, bl-max-level = 0xfff) takes the 12-bit brightness as a
 * MIPI DCS 0x51 long write with two payload bytes, low byte first (Linux
 * mipi_dsi_dcs_set_display_brightness layout; the DT has no bl-inverted-dbv).
 * UEFI (stock DisplayDxe) leaves the DSI link in video mode and the panel
 * awake, so only DCS commands are needed from XNU.  The DSI0 controller is
 * the same dsi-ctrl-hw-v2.4 block proven on gta4l (SM4250/SM6115): the command
 * is sent through the command DMA path with all touched registers preserved
 * and restored afterwards.
 *
 * Boot argument j606f-bl=<mask> (0/absent: inert):
 *   1  dump the handoff registers and run the test pulse (0x3ff for 3 s,
 *      then restore 0x7ff)
 *   2  start the OS-facing backlight service (J606fBacklight.cpp)
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <string.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void IOLog(const char *format, ...);
extern int snprintf(char *buffer, size_t size, const char *format, ...);
extern kern_return_t kernel_thread_start(thread_continue_t continuation,
    void *parameter, thread_t *new_thread);
extern void thread_deallocate(thread_t thread);
extern void thread_terminate(thread_t thread) __attribute__((noreturn));
extern void *IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    vm_address_t *physicalAddress);
extern void FlushPoC_DcacheRegion(vm_offset_t addr, size_t len);

#define JB_ARG "j606f-bl"

#define JB_DSI0_BASE 0x05e94000u
#define JB_DSI0_SIZE 0x400u

/* dsi-ctrl-hw-v2.4 registers (offsets as in the gta4l backend). */
#define JB_DSI_CTRL         0x004u
#define JB_DSI_STATUS0      0x008u
#define JB_DSI_CMD_DMA_CTRL 0x03cu
#define JB_DSI_CMD_CFG0     0x040u
#define JB_DSI_CMD_CFG1     0x044u
#define JB_DSI_DMA_BASE     0x048u
#define JB_DSI_DMA_LEN      0x04cu
#define JB_DSI_TRIG_CTRL    0x084u
#define JB_DSI_TRIG_DMA     0x090u
#define JB_DSI_ERR_INT_MASK0 0x10cu
#define JB_DSI_INTR_CTRL    0x110u
#define JB_DSI_CLK_CTRL     0x11cu

#define JB_DSI_CMD_DONE      0x00000001u
#define JB_DSI_CMD_MASK_DONE 0x00000002u

#define JB_MIN_LEVEL  1u
#define JB_MAX_LEVEL  0xfffu
#define JB_BOOT_LEVEL 0x7ffu
#define JB_TEST_LEVEL 0x3ffu

/* Shared with the OS-facing service (J606fBacklight.cpp) and the diag line.
 * [0] service stage, [1] requests, [2] last service level, [3] last service
 * result, [4] scheduler stage, [5] scheduler error, [6] last sent dbv,
 * [7] last cmd done flag. */
volatile uint32_t j606f_backlight_state[8];
volatile uint32_t j606f_bl_dsi_state[8];

static vm_offset_t jb_dsi;
static vm_offset_t jb_packet;
static uintptr_t jb_packet_phys;
static bool jb_started;
static uint32_t jb_mask;

static uint32_t
jb_rd(uint32_t off)
{
	return *(volatile uint32_t *)(jb_dsi + off);
}

static void
jb_wr(uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(jb_dsi + off) = value;
}

static int
jb_dsi_send(uint32_t word0, uint32_t word1, uint32_t len)
{
	uint32_t *words = (uint32_t *)jb_packet;
	uint32_t saved_ctrl, saved_dma, saved_cfg0, saved_cfg1;
	uint32_t saved_trig, saved_intr, saved_clk;
	uint32_t intr, status = 0, trig, i;
	int done = 0;

	if (jb_dsi == 0 || jb_packet == 0) {
		return 0;
	}
	words[0] = word0;
	words[1] = word1;
	words[2] = 0xffffffffu;
	words[3] = 0xffffffffu;
	FlushPoC_DcacheRegion((vm_offset_t)jb_packet, 0x1000u);
	__asm__ volatile("dsb sy" ::: "memory");

	saved_ctrl = jb_rd(JB_DSI_CTRL);
	saved_dma = jb_rd(JB_DSI_CMD_DMA_CTRL);
	saved_cfg0 = jb_rd(JB_DSI_CMD_CFG0);
	saved_cfg1 = jb_rd(JB_DSI_CMD_CFG1);
	saved_trig = jb_rd(JB_DSI_TRIG_CTRL);
	saved_intr = jb_rd(JB_DSI_INTR_CTRL);
	saved_clk = jb_rd(JB_DSI_CLK_CTRL);

	j606f_bl_dsi_state[4] = saved_ctrl;
	j606f_bl_dsi_state[5] = saved_dma;
	j606f_bl_dsi_state[6] = saved_trig;
	j606f_bl_dsi_state[7] = saved_clk;

	trig = (saved_trig & ~0x1fffu) | 0x00001004u;

	jb_wr(JB_DSI_CTRL, saved_ctrl | 0x00000001u | 0x00000004u);
	jb_wr(JB_DSI_CMD_DMA_CTRL, saved_dma | (1u << 26));
	jb_wr(JB_DSI_CMD_CFG0, 8u);
	jb_wr(JB_DSI_CMD_CFG1, 0x2cu | (0x3cu << 8) | (1u << 16));
	jb_wr(JB_DSI_TRIG_CTRL, trig);
	jb_wr(JB_DSI_INTR_CTRL, saved_intr | JB_DSI_CMD_MASK_DONE);
	intr = jb_rd(JB_DSI_INTR_CTRL);
	jb_wr(JB_DSI_INTR_CTRL, intr | JB_DSI_CMD_DONE);
	jb_wr(JB_DSI_DMA_BASE, (uint32_t)jb_packet_phys);
	jb_wr(JB_DSI_DMA_LEN, len);
	jb_wr(JB_DSI_TRIG_DMA, 1u);
	__asm__ volatile("dsb sy" ::: "memory");

	for (i = 0u; i < 2000u; i++) {
		status = jb_rd(JB_DSI_INTR_CTRL);
		if (status & JB_DSI_CMD_DONE) {
			done = 1;
			break;
		}
		IODelay(100u);
	}

	j606f_bl_dsi_state[0] = (uint32_t)done;
	j606f_bl_dsi_state[1] = status;
	j606f_bl_dsi_state[2] = jb_rd(JB_DSI_STATUS0);
	j606f_bl_dsi_state[3] = jb_rd(JB_DSI_ERR_INT_MASK0);

	jb_wr(JB_DSI_CTRL, saved_ctrl);
	jb_wr(JB_DSI_CMD_DMA_CTRL, saved_dma);
	jb_wr(JB_DSI_CMD_CFG0, saved_cfg0);
	jb_wr(JB_DSI_CMD_CFG1, saved_cfg1);
	jb_wr(JB_DSI_TRIG_CTRL, saved_trig);
	jb_wr(JB_DSI_INTR_CTRL, saved_intr);
	jb_wr(JB_DSI_CLK_CTRL, saved_clk);
	__asm__ volatile("dsb sy" ::: "memory");
	return done;
}

/* DCS 0x51 long write (3 data bytes: 0x51, dbv low, dbv high). */
int
j606f_bl_set(uint32_t dbv)
{
	uint32_t word1;
	int done;

	if (dbv > JB_MAX_LEVEL) {
		dbv = JB_MAX_LEVEL;
	}
	word1 = 0xff000000u | (((dbv >> 8) & 0xffu) << 16) |
	    ((dbv & 0xffu) << 8) | 0x51u;
	done = jb_dsi_send(0xc0390003u, word1, 8u);
	j606f_backlight_state[6] = dbv;
	j606f_backlight_state[7] = (uint32_t)done;
	return done;
}

static void
jb_thread(void *arg, wait_result_t wait_result)
{
	uint32_t mask = jb_mask;
	int done;
	(void)arg;
	(void)wait_result;

	j606f_backlight_state[4] = 1u;
	jb_dsi = ml_io_map(JB_DSI0_BASE, JB_DSI0_SIZE);
	if (jb_dsi == 0) {
		j606f_backlight_state[5] = 1u;
		goto out;
	}
	if (jb_mask & 1u) {
		vm_address_t phys = 0;
		jb_packet = (vm_offset_t)IOMallocContiguous(0x1000u, 0x1000u,
		    &phys);
		jb_packet_phys = (uintptr_t)phys;
		if (jb_packet == 0 || jb_packet_phys == 0) {
			j606f_backlight_state[5] = 2u;
			goto out;
		}
		j606f_backlight_state[4] = 2u;
		done = jb_dsi_send(0xc0390003u,
		    0xff000000u | ((JB_TEST_LEVEL & 0xffu) << 8) |
		    ((JB_TEST_LEVEL >> 8) << 16) | 0x51u, 8u);
		j606f_backlight_state[2] = JB_TEST_LEVEL;
		j606f_backlight_state[3] = (uint32_t)done;
		if (!done) {
			j606f_backlight_state[5] = 3u;
			goto out;
		}
		IOSleep(3000u);
		done = jb_dsi_send(0xc0390003u,
		    0xff000000u | ((JB_BOOT_LEVEL & 0xffu) << 8) |
		    ((JB_BOOT_LEVEL >> 8) << 16) | 0x51u, 8u);
		j606f_backlight_state[6] = JB_BOOT_LEVEL;
		j606f_backlight_state[7] = (uint32_t)done;
		j606f_backlight_state[4] = 3u;
	}
	if (jb_mask & 2u) {
		extern void j606f_backlight_start(void) __attribute__((weak_import));
		if (j606f_backlight_start != (void *)0) {
			j606f_backlight_start();
		}
	}
	j606f_backlight_state[4] = 4u;
out:
	thread_terminate(current_thread());
}

void
j606f_bl_probe(void)
{
	thread_t thread = NULL;

	if (jb_started) {
		return;
	}
	jb_started = true;
	if (!PE_parse_boot_argn(JB_ARG, &jb_mask, sizeof(jb_mask)) ||
	    jb_mask == 0u) {
		return;
	}
	IOLog("j606f bl: probe mask=%u\n", jb_mask);
	if (kernel_thread_start(jb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		j606f_backlight_state[5] = 9u;
	}
}

unsigned
j606f_bl_diag(char *out, unsigned cap)
{
	if (out == 0 || cap < 32u) {
		return 0u;
	}
	if (!jb_started) {
		out[0] = 0;
		return 0u;
	}
	return (unsigned)snprintf(out, cap,
	    "jb=%x/%x/%x/%x/%x/%x svc=%x/%x/%x/%x",
	    jb_mask, j606f_backlight_state[4], j606f_backlight_state[5],
	    j606f_backlight_state[6], j606f_backlight_state[7],
	    j606f_bl_dsi_state[1],
	    j606f_backlight_state[0], j606f_backlight_state[1],
	    j606f_backlight_state[2], j606f_backlight_state[3]);
}
