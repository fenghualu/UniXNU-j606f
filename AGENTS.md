# Device agent guide

This repository owns the Lenovo Tab P11 (TB-J606F) board DTS, peripheral
wiring, component selections, firmware inputs, partition layout and packaging.

## Read first

Read `README.md` and the following UniXNU documentation before changing the port:

| Task | Required reading |
| --- | --- |
| Every port | [Porting](https://unixnu.com/porting/), [device repository](https://unixnu.com/porting/device-repository), [component catalog](https://unixnu.com/reference/components), UniXNU `components.toml` |
| Hardware | [Device tree](https://unixnu.com/porting/device-tree), [matching](https://unixnu.com/drivers/device-tree-matching), `UniXNU-sm6115-common` README, AGENTS, soc.toml and DTSI |
| Component | Its site page, README, catalog build command, dependencies and source |
| Kernel | [Source and patches](https://unixnu.com/xnu/source-and-patches), [patch reference](https://unixnu.com/xnu/patch-reference), selected OS profile |
| Images | [Prelink](https://unixnu.com/concepts/prelink), [payload](https://unixnu.com/concepts/payload), [UEFI](https://unixnu.com/porting/uefi-firmware) |
| Verification | [Building](https://unixnu.com/building), [bring-up](https://unixnu.com/porting/bring-up) |

## Work

- Keep board-specific changes in this repository; shared SM6115 resources belong
  in `UniXNU-sm6115-common`.
- `j606f` currently builds only for `ipados-17.7.11-21H461` with 4 KiB CPU pages.
- SM6115 is ARMv8.0 without PAN; keep `CONFIG_XNU_NATIVE_PAN=n`.
- Do not enable `CONFIG_XNU_SHENG_PMGR`, board power patches or gta4l-specific
  archives (`build-gta4l-*`, `build-platform-power.py`) without adding the
  matching archive builder and verifying it for this board.
- Keep the firmware `FVMAIN` size at `0x521000`; `0x522000` does not boot on J606F.
- Never write `xbl`, `abl`, `tz`, `hyp`, `devcfg`, `modem*`, `persist`, `fsg`
  or other bootloader/calibration partitions. Use `fastboot boot` (RAM only)
  first; reboot to bootloader before each `fastboot boot` attempt on J606F.

## Packaging

```sh
scripts/package.sh --dry-run --os 17
scripts/package.sh --os 17 --page-size 4k --unixnu ../UniXNU --uefi ../uefi-j606f
```

`scripts/package.sh` is shared and must stay identical to
`UniXNU/examples/device/scripts/package.sh`. Board values live in `board.toml`.

## Porting record

Read `porting.toml` and the [record guide](https://unixnu.com/porting/records)
before implementation. Update each affected area's findings or evidence with
its code change. Run `python3 scripts/porting-record.py check --device ../UniXNU-j606f`
from the `UniXNU` checkout. When `porting.toml` changes, keep the `device`
fields in sync with `board.toml`.
