# UniXNU for Lenovo Tab P11 (TB-J606F)

UniXNU device repository for the Lenovo Tab P11 (TB-J606F), Qualcomm SM6115P
(Snapdragon 662). The bootloader is unlocked (`ro.boot.flash.locked=0`); the
board is booted with the Mu-Silicium `j606fPkg` UEFI firmware, which is extended
with UniXNU and DarwinBoot.

## Current state

Verified on hardware via RAM-only `fastboot boot` (no partitions written): the
board boots through Mu-Silicium UEFI -> UniXNU menu -> DarwinBoot -> XNU and
reaches **XNU root filesystem mount**, panicking with
`Failed to mount root device` (`IOKitBSDInit.cpp:984`) because no UFS root
filesystem driver/image is attached yet. `arm_init`, IOKit and AMFI all pass.
This matches the documented first-stage bring-up milestone of other Qualcomm
ports in UniXNU (such as SM7435 `dizi`).

The baseline targets iPadOS 17.7.11 (21H461) with 4 KiB CPU pages:

- `[components]`: `ArmDTPlatform`, `ArmCpu`, `SoftwareAES`, `RamBlock`,
  `XnuPrelink`, `DarwinBoot`, `GopFramebuffer`, `AppleKeyStoreState`,
  `QcomGeniSpi`.
- `[arch] page_size = 4096`, `configs/j606f_defconfig` with PAN disabled.
- `[bootimg.image]`: Android boot image header v1, base `0x40000000`, kernel
  offset `0x8000`, ramdisk offset `0x01000000`, tags offset `0x100`, pagesize
  4096, gzip kernel with appended DTB (BOOT partition 100663296 bytes).
- `[payload]`: 80 MiB `J606FESP` FAT volume, single ADT DRAM range
  `0x40000000+0x180000000` (6 GiB including the `0x7c900000..0x80000000` hole),
  `panic_screen = true` (draws panic text on the 1200x2000 framebuffer).
- `kernel_args`: `-v serial=3 debug=0x14e keepsym=1 armcpu-timer-intid=19 cpus=4
  armcpu-spi-ipi=1 armcpu-spi-ipi-base=536`.
  **`cpus` must stay at 4 for now**: XNU is built with `MACHINE_CONFIGS=BCM2837`
  (`MAX_CPUS=4`); `cpus=8` triggers a silent pre-console `Assert` in
  `ml_parse_cpu_topology` (`cpu->cpu_id < MAX_CPUS`) unless an SMP patch raising
  `MAX_CPUS` is applied.
- ADT identity: iPad7,1 17.7.11 (`chip_id = "8011"`), buttons
  hold/voldown/volup, `sleep-disabled = 1` and **`vmm-present = 1`** in
  `[adt.defaults.u32]` so AMFI does not panic with `AMFI: No PMGR?` before the
  `sheng` PMGR bridge (`sheng-pmgr`) is ported.
- UniXNU core comes from the `fenghualu/UniXNU` fork (SM6115-qualified patches
  and the entry-probe physical-address-flag fix); UEFI firmware comes from
  `fenghualu/uefi-j606f`.

Hardware still to adapt: UFS storage (and an iPadOS root image on a dedicated
partition to pass root mount; inventory in `docs/ufs-sm6115.md`), display
server/backlight for this unit's Novatek NT36523W panel, Novatek NVT-ts touch,
power/battery, audio, Wi-Fi/Bluetooth and GPU. Note that the panel and touch
controller in the `gta4l` Himax references belong to the *other* TB-J606F SKU.
See `porting.toml` for the per-area record.

## Hardware summary

| | |
| --- | --- |
| SoC | Qualcomm SM6115P (SD662), 4x Cortex-A53 + 4x Cortex-A73, GICv3, 19.2 MHz arch timer |
| RAM | 6 GiB, three live DRAM banks with a hole at `0x7c900000..0x80000000` |
| Storage | UFS (`ufshc@4804000` + QMP PHY), boot_a on sde11, boot_b on sde31, userdata on sda15 |
| Display | 11-inch 2000x1200 portrait, **this unit: BOE + Novatek NT36523W** (live ZUI 14 cmdline `msm_drm.dsi_display0=qcom,mdss_dsi_nt36523w_boe_2k_video`; alternate SKU: BOE + Himax HX83102P), UEFI GOP framebuffer at `0x5c000000` (1200x2000, stride 4800) |
| Touch | **This unit: Novatek NVT-ts on SPI0 CS1** (`spi0.1` at `4a88000.spi`, host-download firmware); alternate SKU: Himax HX83102E on SPI2 (10 MHz, spi-cpha, irq GPIO86, reset GPIO54) |
| Power | PM6125 + PMI632 + SMB1355 charger, MM8013 fuel gauge (i2c0@0x55), FUSB302B Type-C (irq GPIO97) |
| Network | WCN3990 Wi-Fi + Bluetooth (Wi-Fi-only TB-J606F variant) |
| Audio | LPASS + WCD937x codec, four AW88258 speaker amplifiers on i2c0 0x34..0x37 |

## Layout

- `board.toml` — board configuration (schema v2).
- `feeds.toml` — SoC source pin (`gta4lunix/UniXNU-sm6115-common`).
- `configs/j606f_defconfig` — kernel configuration.
- `dts/j606f.dts` — board hardware DTS (includes `sm6115.dtsi`).
- `patches/xnu/series` — board patches (empty so far).
- `porting.toml` — structured porting record (areas updated as bring-up progresses).
- `docs/ufs-sm6115.md` — SM6115 UFS controller, GCC, PHY and SMMU inventory for the
  Stage 6 storage/root milestone.
- `scripts/package.sh` — packaging entry point compatible with the UniXNU core CLI.
- `.github/workflows/package.yml` — full cloud build (requires `macos-26` / Xcode
  26.6; `macos-15` fails on `-Wno-unnecessary-virtual-specifier` under `-Werror`).
- `.github/workflows/firmware-linux.yml` — fast UEFI-only build on Ubuntu (~3 min);
  output `SILICIUM_UEFI.fd` for repacking `boot.img` without a macOS runner.
- `.github/workflows/payload-linux.yml` — fast payload-only rebuild on Ubuntu
  (~3 min) reusing a prelinked `kernel.macho` (supports optional reset-probe
  overrides for bring-up bisection).
- `.github/workflows/porting-record.yml` — porting record validation.

## Cloud build

1. Push this repository to GitHub and populate `fenghualu/uefi-j606f`
   referenced in `.github/workflows/package.yml` (if kept private, set
   `UEFI_REPO_TOKEN` in repository secrets). The firmware checkout must be a
   Mu-Silicium tree containing `Platforms/Lenovo/j606fPkg`,
   `Resources/Configs/j606f.toml`, `Resources/DTBs/j606f.dtb`, `Binaries/j606f`
   and the UniXNU/DarwinBoot modules.
2. Run the `package` workflow (OS `17`, page size `4k`).
3. Download the `images-17-4k` artifact (`boot.img`, `payload.img`,
   `kernel.macho`, `package.manifest.json`).

Local dry run of the resolved packaging command:

```sh
scripts/package.sh --dry-run --os 17
```

Test boot without writing any partition (the J606F ABL accepts `fastboot boot`
once per bootloader session; reboot to bootloader before each attempt):

```sh
fastboot boot boot.img
```

> Never write `xbl`, `abl`, `tz`, `hyp`, `devcfg`, `modem*`, `persist`, `fsg`
> or other bootloader/calibration partitions. Only `boot_a`/`boot_b` are
> candidates for flashing after a RAM-only boot succeeds.

## References

- UniXNU porting docs: <https://unixnu.com/porting/>
- J606F UEFI/Windows port: `Yar1klamer/j606f-uefi-windows`
- J606F mainline Linux / pmOS: `Yar1klamer/j606f-postmarketos`
- SM6115 reference UniXNU device: `gta4lunix/UniXNU-gta4l`
