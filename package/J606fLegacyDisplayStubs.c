// SPDX-License-Identifier: BSD-2-Clause-Patent
// Weak link-time fallbacks for the optional shared boot-progress hooks.
//
// The Legacy display probe was written for boards whose kernel carries the
// shared boot-progress layer.  gta4l S5s has CONFIG_XNU_BOOT_PROGRESS=0, so
// those symbols are absent.  These weak definitions keep the probe's
// optional null checks meaningful without changing the display path: the
// prepare hook reports "no writer active", the anchor declines, and the
// stage text is discarded.  A real strong implementation, if the board
// enables it later, overrides every definition here.
#include <stddef.h>
#include <stdint.h>

__attribute__((weak)) int
boot_progress_prepare_scanout(void)
{
	return 1;
}

__attribute__((weak)) void
boot_progress_cancel_scanout(void)
{
}

__attribute__((weak)) void
boot_progress_stage(const char *stage)
{
	(void)stage;
}

__attribute__((weak)) int
boot_progress_pulse_anchor(uintptr_t base, uint64_t bytes, unsigned width,
    unsigned height, unsigned stride)
{
	(void)base;
	(void)bytes;
	(void)width;
	(void)height;
	(void)stride;
	return 0;
}

/* j606f bring-up: no key-store probe archive is linked yet. The display probe
 * calls this once before class registration; a real key-store probe linked
 * later overrides this weak definition. */
__attribute__((weak)) void
native_keyevents_probe(void)
{
}

/* j606f bring-up: no DSI backlight service yet, so panel power requests from
 * the framebuffer stay no-ops (the ABL/UEFI leaves the panel lit). */
__attribute__((weak)) int
gta4l_dsi_panel_sleep(void)
{
	return 0;
}

__attribute__((weak)) int
gta4l_dsi_panel_wake(void)
{
	return 0;
}

/* j606f bring-up: the board probe is shared with gta4l and still references
 * gta4l's UFS probe hooks and the fork's native RAM block readiness flag.
 * Those archives are not part of j606f yet; weak no-op fallbacks keep the
 * display path linkable while still allowing a real definition to override. */
__attribute__((weak)) void
gta4l_s5z22_probe_line(char *out, size_t size)
{
	(void)out;
	(void)size;
}

__attribute__((weak)) void
gta4l_s5z26_probe_line(char *out, size_t size)
{
	(void)out;
	(void)size;
}

__attribute__((weak)) volatile uint32_t native_ram_block_ready = 0;

/* j606f bring-up: no persistent UFS store backend yet. NativeRamBlock
 * weak-imports these hooks; zero mode keeps the Data disk volatile while its
 * 128 MiB seed stays on the RAM-backed sparse path. */
__attribute__((weak)) unsigned
native_ufs_store_mode(void)
{
	return 0;
}

__attribute__((weak)) int
native_ufs_store_open(uint64_t block, uint64_t *first, const char **why)
{
	(void)block;
	(void)first;
	(void)why;
	return 0;
}

__attribute__((weak)) int
native_ufs_store_read(uint64_t block, uint32_t count, void *dst)
{
	(void)block;
	(void)count;
	(void)dst;
	return 0;
}

__attribute__((weak)) int
native_ufs_store_write(uint64_t block, uint32_t count, const void *src)
{
	(void)block;
	(void)count;
	(void)src;
	return 0;
}

__attribute__((weak)) int
native_ufs_store_write_sector(uint64_t block, uint32_t sector, const void *src)
{
	(void)block;
	(void)sector;
	(void)src;
	return 0;
}

__attribute__((weak)) int
native_ufs_store_sync(void)
{
	return 0;
}

__attribute__((weak)) unsigned
native_ufs_store_gpt_check(void)
{
	return 0xff;
}

__attribute__((weak)) volatile uint32_t gta4l_store_cut_mode = 0;
