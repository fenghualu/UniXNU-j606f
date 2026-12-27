# SM6115 UFS inventory for TB-J606F

Working inventory for the Stage 6 UFS/root milestone. Nothing here has been
written to the tablet; all device data below was read through the RAM-only
read-only extractor or comes from public sources.

## Live partition layout (measured)

The RAM extractor enumerated `/proc/partitions`, `/sys/class/block/*/{start,size,uevent}`
and `fdisk -l` (see `docs/notes` in `Yar1klamer/j606f-postmarketos` for the
board-side background):

| LUN | Size | Logical sector | Contents |
| --- | --- | --- | --- |
| `sda` (LUN 0) | 123,371,257,856 B (`30119936` 脳 4 KiB) | 4096 B | GPT: `recovery_a/b` (sda9/10), `metadata` (sda13), `super` (sda14), `userdata` (sda15), etc. |
| `sdb` | 8 MiB | 4096 B | `xbl_a` = sdb1, start 48 (512-B units), size 7168 (3,670,016 B); `xbl_config_a` = sdb2 |
| `sdc` | 8 MiB | 4096 B | `xbl_b` = sdc1, `xbl_config_b` = sdc2 |
| `sdd` | 128 MiB | 4096 B | `ALIGN_TO_128K_1`, `cdt`, `ddr` |
| `sde` (boot LUN) | 4 GiB | 4096 B | `boot_a` = sde11 (start 523312, size 196608 = 100,663,296 B), `boot_b` = sde31 (start 1303344, size 196608), `dtbo_a/b` = sde17/sde37, `xbl`-side boot partitions are on sdb/sdc |
| `sdf` | 128 MiB | 4096 B | `modemst1/2`, `fsg`, `fsc` |

`userdata` (`sda15`) starts at 512-byte unit 26,106,176 and spans 214,853,272
units: 4 KiB LBA 3,263,272..30,119,930, i.e. 110,004,875,264 bytes. `board.toml`
stores the 512-byte-unit form (`[userdata] first_lba/last_lba/lba_bytes`); the
byte offsets are identical to the 4 KiB form.

`boot_a` is Android boot header v2 (base 0, kernel 15,450,736 B gzip, ramdisk
709,211 B, dtb section 3,126,775 B at offset 16,171,008). Its DTB section holds
11 FDTs; index 1 (`qcom,msm-id = <0x1bd 0x10000 0x1a4 0x10000>`, 332,785 B) is
`Resources/DTBs/j606f.dtb` in `fenghualu/uefi-j606f`.

## UFS controller and PHY

| Item | SM6115 value | Source |
| --- | --- | --- |
| UFS HC | `ufshc@4804000`, `reg = <0x4804000 0x3000>, <0x4810000 0x8000>` (`std`, `ice`) | mainline `sm6115.dtsi`; stock `stock_live_S120184.dts` |
| Interrupt | GIC SPI 356, level-high | mainline `sm6115.dtsi` (stock: `<0x0 0x164 0x4>`) |
| PHY | `phy@4807000` size 0x1000, `qcom,sm6115-qmp-ufs-phy` (stock `qcom,ufs-phy-qmp-v3-660`) | mainline `sm6115.dtsi`; stock DTS |
| Lanes | 1 per direction (`lanes-per-direction = <1>`) | mainline / stock DTS |
| SMMU | `<&apps_smmu 0x100 0>` (stream 0x100, mask 0) | mainline `sm6115.dtsi` |
| Apps SMMU | `iommu@c600000` size 0x80000, `qcom,sm6115-smmu-500` / `arm,mmu-500`, global IRQ GIC SPI 81 + context IRQs 88.. | mainline `sm6115.dtsi` |
| ICE | `ufsice@4810000`, `qcom,ice` | stock DTS |

## GCC (bengal) UFS resources

GCC base is `0x1400000` (size 0x1f0000) on SM6115 鈥?not `0x100000` as on
SM8550. Clock IDs below are the same in the mainline binding
(`include/dt-bindings/clock/qcom,gcc-sm6115.h`) and the downstream stock DTS.

| Resource | Clock ID / reset | GCC offset | Notes (mainline `gcc-sm6115.c`) |
| --- | --- | --- | --- |
| `gcc_ufs_phy_axi_clk` (`core_clk`) | 118 | enable/halt 0x45010 (hwcg same reg) | branch |
| `gcc_sys_noc_ufs_phy_axi_clk` (`bus_aggr_clk`) | 115 | 0x45098 | branch |
| `gcc_ufs_phy_ahb_clk` (`iface_clk`) | 117 | 0x45014 | branch |
| `gcc_ufs_phy_unipro_core_clk` (`core_clk_unipro`) | 126 | 0x45040 | branch |
| `gcc_ufs_phy_tx_symbol_0_clk` | 125 | 0x45018 | `BRANCH_HALT_SKIP` |
| `gcc_ufs_phy_rx_symbol_0_clk` | 124 | 0x4501c | `BRANCH_HALT_SKIP` |
| `gcc_ufs_phy_ice_core_clk` | 120 | 0x45044 | branch |
| `gcc_ufs_phy_phy_aux_clk` | 122 | 0x45078 | branch (PHY ref_aux_clk) |
| `gcc_ufs_clkref_clk` | 165 | 0x8c000 | branch |
| `gcc_ufs_phy_gdsc` | GDSC 1 | 0x45004 (`gdscr`) | `PWRSTS_OFF_ON` |
| `gcc_ufs_phy_bcr` | reset 3 | 0x45000 | reset bit 0 |
| `ref_clk` | 鈥?| RPMh `RPM_SMD_XO_CLK_SRC` (19.2 MHz) | not GCC |

Suggested branch enable value: bit 0 = 1, and clear/understand the hardware
gating bit (bit 1) as `gcc-sm6115.c` marks hwcg on both the branch regs and
`GDSCR` (the SM8550 `GccUfs.h` findings about `CLK_OFF` on hardware-gated
branches apply the same way).

## Differences from ShengUfs's SM8550 target

| Item | ShengUfs (SM8550 "sheng") | TB-J606F (SM6115) |
| --- | --- | --- |
| GCC base | 0x00100000 | 0x1400000 |
| UFS HC | 0x01d84000 | 0x4804000 (ICE 0x4810000) |
| UFS PHY | 0x01d80000 | 0x4807000 |
| Apps SMMU | stream 0x60, driver-owned takeover constants | SMMU-500 at 0xc600000, stream 0x100 mask 0 |
| Storage | UFS + eMMC on sheng | UFS only (LUN sda userdata, sde boot LUN) |
| Reset/GDSC/clock offsets | 0x77004..0x770e4 / 0x9e000 | 0x45000..0x45098 / 0x8c000 |

The firmware (Mu-Silicium `UFSDxe`) leaves the controller and link in a
working HS state before DarwinBoot/UniXNU run, so the ShengUfs "adopt
firmware state" path (request-list takeover, hybrid IRQ/polling completion,
queued slots) is the right starting point. The hardcoded SM8550 constants and
SMMU takeover in `NativeUfs.cpp`, `GccUfs.h` and `SmmuTakeover.h` must be made
SM6115-aware (or a separate SM6115 provider added).

## References

- Mainline: `arch/arm64/boot/dts/qcom/sm6115.dtsi`, `drivers/clk/qcom/gcc-sm6115.c`,
  `include/dt-bindings/clock/qcom,gcc-sm6115.h`, `drivers/ufs/host/ufs-qcom.c`.
- Stock downstream DTS: `j606f-postmarketos/docs/notes/stock_dt/stock_live_S120184.dts`
  (lines ~1864-1960 for `ufsice`/`ufsphy`/`ufshc`, ~3187 for GCC).
- UniXNU: `docs/porting/ufs.md`, `components.toml` entry `ShengUfs`
  (revision `31f953f472bc6c06a0483585583283a7fb3ff2ce`), `drivers/ShengUfs`
  (`NativeUfs.cpp`, `GccUfs.h`, `SmmuTakeover.h`, `RootLayout.h`).

## Measured snapshot (2026-12-27, phase-1 probe on hardware)

The read-only probe (`j606f-ufs-probe=1`) panicked at `bsd_init` with:

- UFS HC: `cap=0x15870dff`, `ver=0x00000300`, `hcpid=0`, `is=0`, `ie=0`,
  `hcs=0x0000000f` (DPS + UTRL/UTMR ready), `hce=1`, `utrl=0x50c33000:0`,
  `dbr=0`, `rsr=1`, `uic=1`, `a1=0x15a10000`, `a2=0`, `a3=5`, all `uec*` 0.
  The firmware left the host enabled with UTRL at 0x50c33000 and idle.
- GCC: `gdsc=0xa8220000` (bit31 powered), `bcr=0`, `axi=0x229`, `ahb=0x9`,
  `tx=1`, `rx=1`, `uni=0x229`, `ice=0x429`, `aux=0x9`, `sno=1`, `clk=1`
  (all UFS branches enabled; no clock init needed if adopting firmware state).
- Apps SMMU: `scr0=0x00250405` 鈥?**CLIENTPD bit0 = 1**, i.e. the client port is
  disabled and all SMMU traffic bypasses translation; `idr0=0x4c017e32`
  (50 SMR groups), `idr1=0x50000030` (48 context banks), `idr2=0x00000501`.
  Stream 0x100 matches SMR[3] = `0x80000100`, `S2CR[3]=0x00000002`
  (CBNDX 2), `CBAR=0x1f000`, `SCTLR=0` on the CBNDX-2 read. Because
  CLIENTPD=1 the stale stream entry does not translate DMA; physical addresses
  work (same conclusion as gta4l's read-only B10.2 gate: CLIENTPD=1 bypasses).

Phase-2 probe (`j606f-ufs-probe=2`) adopts UTRL with a static 16 KiB DMA
buffer, issues NOP OUT / Query bCurrentPowerMode / START STOP UNIT (LU 0xD0
power ACTIVE) / TEST UNIT READY / READ CAPACITY(10) / READ(10) of the LUN 0
GPT header and entries, and panics with the decoded values (read-only).

First phase-2 run (run 52126452755, 2026-12-27): UTRL adoption, NOP OUT,
Query, SSU, TUR and READ CAPACITY(10) all succeeded; READ CAPACITY returned
`last=0x01cb97ff`, `blk=0x1000` (30,119,936 × 4096 = 123,371,257,856 B),
exactly matching the measured LUN 0 `sda` size. The GPT check failed only
because `rd_cdb` requested LBA 0 (protective MBR) instead of LBA 1 (primary
GPT header); corrected to LBA 1 in commit `9832869`.

Phase-2 verified run (run 52128525884, 2026-12-27, commit `9832869`): all
commands succeeded (`nop=0/2000`, `qry=0`, `pb=0x11`, `pa=0x11`,
`ssu=0/00/00`, `tur=0/00/00`, `rc=0/00/00`, `hd=0/00/00`, `ent=0/00/00`).
Static DMA buffer `phys=0x6b938000` (below 4 GiB, contiguous), GPT header
signature `0x20494645:0x54524150` = `EFI PART`, `cnt=0x20`, `esz=0x80`,
`elba=2`, `usable=6..0x1cb97fa`, and `userdata` found at GPT index `0xe`
(4 KiB LBA `0x31cb28..0x1cb97fa` = 3,263,272..30,119,930, 110,004,875,264 B),
matching the Android `sda15` geometry in `board.toml`. This proves the
firmware-left controller can be adopted and read from XNU with no GCC or
SMMU reprogramming: implement the production SM6115 UFS provider on this
exact sequence.

## Diagnostic probe (read-only)

`package/J606fUfsProbe.c` (archive recipe `scripts/build-j606f-ufs-probe.py`,
linked via `CONFIG_XNU_EXTRA_LD_ARCHIVES`, hooked at `bsd_init()` entry by
`patches/xnu/j606f-ufs-probe.patch`) reads the UFS host/GCC/SMMU registers
above and panics with a compact summary on the framebuffer panic screen when
the kernel argument `j606f-ufs-probe=1` is present. It writes no register and
no device. The kernel argument is temporary and must be removed once the
snapshot has been captured.

Firmware build note (2026-12-27): the full macOS package compiles the
`fenghualu/uefi-j606f` FD with Homebrew clang; that FD crashes in
`ShmBridgeDxe.dll+0x5394` (FAULT, ESR 0x96000046, FAR 0x10AC000) during DXE on
this tablet, whereas the Ubuntu-built FD of the same commit (`firmware-linux`
artifact, sha256 `644efe94鈥, used for `boot_vmm.img`) reaches the kernel.
Until the macOS FD build is fixed, repack the package payload with the
Linux-built FD (`shim + FD` gzip + DTB, `mkbootimg` v1) before flashing/booting.

## Production read-only UFS IOKit provider (2026-12-27)

`package/J606fUfsBlock.cpp` (recipe `scripts/build-j606f-ufs-block.py`,
force-loaded via `CONFIG_XNU_EXTRA_LD_ARCHIVES`) is a board-owned
`IOService` that adopts the firmware-left UFS host using the exact
phase-2 sequence verified above:

- 16 KiB physically contiguous DMA buffer below 4 GiB (`IOBufferMemoryDescriptor`),
  UTRL takeover, NOP OUT, Query bCurrentPowerMode, START STOP UNIT (LU 0xD0),
  TUR and READ CAPACITY(10), then GPT header (LBA 1) + entries parsing to find
  `userdata` (4 KiB LBA `0x31cb28..0x1cb97fa`).
- Publishes the `userdata` geometry in the IOKit registry and exports
  `j606f_ufs_block_read/write/geometry` for kernel-stage verification; single-slot
  polled reads of up to 2 blocks (8 KiB) per READ(10), chunked by callers.
  The original IOStorageFamily `IOBlockStorageDevice` ABI is absent from the
  public-source kernel, so attaching an `IOBlockStorageDevice` subclass to
  `IOBlockStorageDriver` requires a kernelcache `interface-audit.json` and
  generated `original-bindings.S` (as in gta4l / ShengUfs) before APFS can
  consume this provider.
- Read-only by default (`reportWriteProtection` = true, writes return
  `kIOReturnNotWritable`); `j606f-ufs-write=1` is required to enable WRITE(10).
- `j606f-ufs-block-probe=1` panics with a compact IOKit attach + first userdata
  block read summary on the framebuffer panic screen for hardware verification.

No Android partition or GPT entry is written. The RamBlock seed / iPadOS root
volume UUID required for the actual `/` mount is not provisioned yet.

## Next steps

1. Done: phase-1 register snapshot and phase-2 read-only capacity/GPT probe
   verified on hardware (see the two measured sections above).
2. Implement the production SM6115 UFS provider using the verified firmware
   adopt sequence (GCC 0x1400000, HC 0x4804000, SMMU global bypass / stream
   0x100), then expose LUN 0 through IOKit and verify capacity/GPT/known-block
   reads from the XNU storage stack.
3. Build an iPadOS 17.7.11 OS/SystemOS root image (see gta4l
   `docs/building.md` and `configs`/`userdata` policy) and decide where it
   lives: a dedicated GPT partition (never an Android partition) for
   persistence, or a volatile `RamBlock` seed for the first root-mount test.
4. Enable `CONFIG_XNU_NATIVE_UFS=y`, add `native-ufs-root=1` and
   `payload.adt.root_match_volume_uuid`, and test with `fastboot boot` first.
