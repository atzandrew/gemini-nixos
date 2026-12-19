# Gemini PDA vibrator (mainline 6.6)

Status 2026-12-14: **built, not tested on hardware.** Branch
`gemini-vibrator` (base `mt6797-a53-sb` 855c149).

## Hardware and the stock (Android, 3.18) behaviour

The vibration motor hangs directly on the **MT6351 VIBR LDO**. No PWM,
no driver IC, no GPIO: on/off is the LDO enable bit.

Stock sources (gemian/gemini-linux-kernel-3.18):

| Piece | Where | What it does |
|---|---|---|
| DT | `aeon6797_6m_n.dts` `vibrator0: vibrator@0` | `compatible = "mediatek,vibrator"; vib_timer = <25>; vib_limit = <9>; vib_vol = <5>;` |
| HAL | `drivers/misc/mediatek/vibrator/mt6797/vibrator.c` | `vibr_power_set()` writes `RG_VIBR_VOSEL = vib_vol` once at init; `vibr_Enable_HW()` / `vibr_Disable_HW()` write `RG_VIBR_EN` = 1 / 0 |
| Core | `drivers/misc/mediatek/vibrator/vibrator_drv.c` | Android `timed_output` device `vibrator` (`/sys/class/timed_output/vibrator/enable` = ms). hrtimer turns it off. `vibrator_enable(ms)`: if `vib_limit < ms < vib_timer` then `ms = vib_timer` (10..24 ms -> 25 ms); `ms = min(ms, 15000)`; `0` = off. Work queue does the PMIC write. `.shutdown` turns it off. Extra sysfs `vibr_on` (raw on/off). |
| Registers | `upmu_hw.h` (mt6797) | `MT6351_LDO_VIBR_CON0` 0x0A3A, `RG_VIBR_EN` bit 1; `MT6351_VIBR_ANA_CON0` 0x0AE6, `RG_VIBR_VOSEL` bits [10:8] |
| Voltage table | `power/mt6797/pmic.c` `mt6351_VCAM_AF_voltages[]` ("VCAM_AF & VIBR", used by `PMIC_LDO_GEN1(vibr, ...)`) | 1.2, 1.3, 1.5, 1.8, 2.0, **2.8**, 3.0, 3.3 V for VOSEL 0..7 |
| Ramp | `mt6797.dtsi` `ldo_vibr` | `regulator-enable-ramp-delay = <44>` |
| Config | `aeon6797_6m_n_defconfig` | `CONFIG_MTK_VIBRATOR=y` (built in) |

So stock = **2.8 V** (VOSEL 5), fixed, no strength control.
(The comment table in `vibrator.c` lists different values for codes 0..4,
copied from an older PMIC; every source agrees that code 5 = 2.8 V, and
only code 5 is used.)

## Ours

Mainline parts only, no new driver:

1. `delta/drivers/regulator/mt6351-regulator.c`: new `vibr` LDO
   (table regulator: the vendor table above, `vsel` = 0x0AE6 [10:8],
   enable = 0x0A3A bit 1). Same regmap-over-pwrap pattern as the VCN
   rails already there.
2. DTS: `vibr` node under the pwrap `mt6351/regulators`, min = max =
   2.8 V (the regulator core writes VOSEL = 5 at probe, which is what
   the vendor `vibr_power_set()` does at init), enable delay 44 us.
   Plus `vibrator { compatible = "regulator-haptic"; haptic-supply =
   <&mt6351_vibr_reg>; min-microvolt = max-microvolt = 2800000; }`.
3. Config: `CONFIG_INPUT_REGULATOR_HAPTIC=y`, `CONFIG_INPUT_FF_MEMLESS=y`
   (built in, like the stock `CONFIG_MTK_VIBRATOR=y`; the boot image
   alone carries everything).

Result: an input device named `regulator-haptic` with `EV_FF` /
`FF_RUMBLE` (`/dev/input/eventN`). Any non-zero magnitude = motor on
at 2.8 V. feedbackd (Phosh/Plasma Mobile haptics) drives FF_RUMBLE
input devices; it finds them by the udev property
`FEEDBACKD_TYPE=vibra` (check whether the installed feedbackd rules
already tag `regulator-haptic`; if not, a one-line udev rule does it;
not part of this change).

Module-only test for the kernel that is flashed now (no reflash):
`kernel/modules/geminipda-vibrator-test` builds `ff-memless.ko` and
`regulator-haptic.ko` from the unmodified kernel sources plus
`mt6351-vibr-test.ko`, which registers the same VIBR regulator (same
desc, same constraints) and a `regulator-haptic` platform device at
runtime. `vibe-test.py` (stdlib Python) plays one effect.

## Differences from stock

| # | Stock | Ours | Why |
|---|---|---|---|
| 1 | Android `timed_output` sysfs (`/sys/class/timed_output/vibrator/enable`, ms) | Linux input force-feedback (`EV_FF`, `FF_RUMBLE`, effect length in ms) | `timed_output` was Android-staging only and was removed from mainline; input FF is the standard Linux vibrator API (feedbackd, Qt/SDL, `fftest`). |
| 2 | Off timer = MTK hrtimer + work queue | Off timer = `ff-memless` (timer) + `regulator-haptic` work | Same idea, mainline code. |
| 3 | 10..24 ms requests are stretched to 25 ms (`vib_timer`/`vib_limit`) | Not done in the kernel; `vibe-test.py` does it by default (`--raw` to skip). Haptic users should not send 10..24 ms pulses (feedbackd themes use longer ones). | `regulator-haptic` has no such option and has no DT property for it; changing upstream code just for this is not worth it. The motor needs ~25 ms to spin up; shorter pulses are weak, not harmful. |
| 4 | Max 15 s (`min(ms, 15000)`) | ff-memless: length is u16 ms (max 65.5 s); **length 0 = forever** (until stop or close) | Mainline semantics. Closing the device always stops the motor (`regulator_haptic_close`). `vibe-test.py` caps at 15 s like stock. |
| 5 | VOSEL written once in `vib_mod_init` | VOSEL written by the regulator core at registration (`apply_uV`, min == max) | Same register, same value, same moment (boot). |
| 6 | No strength control | No strength control (min = max = 2.8 V) | Kept stock. Possible later: min < max would map FF magnitude to VOSEL 1.2..3.3 V, but the motor was only ever qualified at 2.8 V. |
| 7 | `.shutdown` turns the motor off | No shutdown hook; suspend turns it off (`regulator_haptic_suspend`), close turns it off | At power-off the PMIC drops all LDOs anyway. A running effect during `reboot` could buzz until the PMIC resets (stock avoids that); low risk. |
| 8 | Extra raw sysfs `vibr_on` | None (debug only on stock) | Use an effect with length 0 for "on until stop". |
| 9 | Enable time: vendor DT `regulator-enable-ramp-delay = <44>` (vendor regulator wrapper) | Same value, as mainline `regulator-enable-ramp-delay` (44 us wait after enable) | Same meaning in mainline. |

## Test plan (user, on the device)

Read-only checks done 2026-12-14: kernel `6.6.157`, no
`regulator-haptic` / `ff-memless` in it, regulators `vibr` absent,
`python3` and `evtest` present. Nothing installed or written.

Battery is weak: tests are short pulses only.

### A. Module-only (current boot image, no flash)

```
scp mt6351-vibr-test.ko regulator-haptic.ko ff-memless.ko vibe-test.py mostic@172.30.1.48:~/
# on the device, as root:
insmod ~/ff-memless.ko
insmod ~/regulator-haptic.ko
insmod ~/mt6351-vibr-test.ko
dmesg | tail -5        # "before: VIBR_CON0=... VOSEL=?" then "vibr registered: ... VOSEL=5"
cat /sys/class/regulator/*/name | grep vibr
grep -A4 regulator-haptic /proc/bus/input/devices
python3 ~/vibe-test.py 200      # one 200 ms buzz
python3 ~/vibe-test.py 15       # stock shaping -> 25 ms tick
python3 ~/vibe-test.py 15 --raw # real 15 ms (compare with the line above)
python3 ~/vibe-test.py 1000     # 1 s
```

Check: buzz felt for each; after each run the regulator is off again:
`cat /sys/class/regulator/regulator.*/state` for the `vibr` one =
`disabled`. dmesg: no `failed to switch regulator` / `cannot set
regulator voltage`.

Unload (reverse order):
```
rmmod regulator_haptic
rmmod mt6351_vibr_test
rmmod ff_memless
```

### B. After the next boot image (with this branch merged)

- `dmesg | grep -i "VCN + VIBR"`; the `vibr` regulator shows
  2800000 uV (`/sys/class/regulator/*/microvolts`), state disabled.
- `regulator-haptic` in `/proc/bus/input/devices`, then the same
  `vibe-test.py` runs (do NOT insmod the test modules on this kernel).
- Suspend while a long effect runs: motor stops; after resume it
  continues only if the effect is still active.
- If feedbackd is installed: `fbcli -E phone-incoming-call` (or any
  event) buzzes.

### Rollback

A: `rmmod` as above (or reboot: nothing is installed permanently).
B: flash the previous boot image.
