# UniXNU for Lenovo Tab P11 (TB-J606F)

UniXNU device repository for the Lenovo Tab P11 (TB-J606F), Qualcomm SM6115P
(Snapdragon 662). The bootloader is unlocked (`ro.boot.flash.locked=0`); the
board is booted with the Mu-Silicium `j606fPkg` UEFI firmware, which is extended
with UniXNU and DarwinBoot.

## Current state

This is an early bring-up skeleton. The baseline targets iPadOS 17.7.11 (21H461)
with 4 KiB CPU pages, using the SM6115 component set and generic kernel archive
plan carried over from the SM6115 reference port (`UniXNU-gta4l`):

- `[components]`: `ArmDTPlatform`, `ArmCpu`, `SoftwareAES`, `RamBlock`,
  `XnuPrelink`, `DarwinBoot`, `GopFramebuffer`, `AppleKeyStoreState`,
  `QcomGeniSpi`.
- `[arch] page_size = 4096`, `configs/j606f_defconfig` with PAN disabled.
- `[bootimg.image]`: Android boot image header v1, base `0x40000000`, kernel
  offset `0x8000`, ramdisk offset `0x01000000`, tags offset `0x100`, pagesize
  4096, gzip kernel with appended DTB.
- `[payload]`: 80 MiB `J606FESP` FAT volume, single ADT DRAM range
  `0x40000000+0x180000000` (6 GiB including the `0x7c900000..0x80000000` hole),
  conservative `kernel_args`.
- ADT identity: iPad7,1 17.7.11 (`chip_id = "8011"`), buttons
  hold/voldown/volup and `sleep-disabled = 1`.

Hardware still to adapt: UFS storage, display/backlight, touch, power/battery,
audio, Wi-Fi/Bluetooth and GPU. See `porting.toml` for the per-area record.

## Hardware summary

| | |
| --- | --- |
| SoC | Qualcomm SM6115P (SD662), 4x Cortex-A53 + 4x Cortex-A73, GICv3, 19.2 MHz arch timer |
| RAM | 6 GiB, three live DRAM banks with a hole at `0x7c900000..0x80000000` |
| Storage | UFS (`ufshc@4804000` + QMP PHY), boot_a on sde11, boot_b on sde31, userdata on sda15 |
| Display | 11-inch 2000x1200 portrait, BOE + Himax HX83102P (alt. Novatek NT36523W), UEFI GOP framebuffer at `0x5c000000` (1200x2000, stride 4800) |
| Touch | Himax HX83102E on SPI2 (10 MHz, spi-cpha, irq GPIO86, reset GPIO54) |
| Power | PM6125 + PMI632 + SMB1355 charger, MM8013 fuel gauge (i2c0@0x55), FUSB302B Type-C (irq GPIO97) |
| Network | WCN3990 Wi-Fi + Bluetooth (Wi-Fi-only TB-J606F variant) |
| Audio | LPASS + WCD937x codec, four AW88258 speaker amplifiers on i2c0 0x34..0x37 |

## Layout

- `board.toml` — board configuration (schema v2).
- `feeds.toml` — SoC source pin (`gta4lunix/UniXNU-sm6115-common`).
- `configs/j606f_defconfig` — kernel configuration.
- `dts/j606f.dts` — board hardware DTS (includes `sm6115.dtsi`).
- `patches/xnu/series` — board patches (empty so far).
- `porting.toml` — structured porting record (all areas `planned`).
- `scripts/package.sh` — packaging script, unmodified copy from
  `UniXNU/examples/device/scripts/package.sh`.
- `.github/workflows/package.yml` — cloud build for `macos-26`.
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
