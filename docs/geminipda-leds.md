# Gemini PDA indicator LEDs

Status (2026-12-14): drivers, DTS and build are done. Nothing has been
tested on the device yet. The device was only read over SSH (bus list, no
LED class devices present).

Branch `gemini-lid-leds` (on `mt6797-a53-sb` 855c149):

- `devices/planet-geminipda/kernel/modules/gemini-leds/`
  - `leds-aw9120.c`: AWINIC AW9120 cover/indicator LEDs, I2C.
  - `leds-mt6351.c`: MT6351 PMIC ISINK0/1, the red/green LED pair.
- `mt6797-gemini-pda.dts`, end of file: `&i2c3` (enabled) with
  `led-controller@2c`, and `&pwrap` / `mt6351-leds`.
- `flake.nix`: `packages.aarch64-linux.gemini-leds` (light module build,
  same pattern as `mt6351-gauge`).

The kernel `config` is unchanged. Both drivers are out-of-tree modules
built against the 855c149 kernel, so they load on the `boot-a53-sb`
kernel (vermagic `6.6.157 SMP preempt mod_unload aarch64`). The DT nodes
need a new boot image (DTB).

## 1. What the vendor kernel has

Sources: stock DTS `arch/arm64/boot/dts/aeon6797_6m_n.dts` and `mt6797.dtsi`,
DWS `drivers/misc/mediatek/dws/mt6797/aeon6797_6m_n.dws` (all `~/src/k318`).
The vendor LED code is not in the k318 checkout, so it was taken from
gemian/gemini-linux-kernel-3.18:

- `drivers/misc/mediatek/leds/{leds_drv.c, mt6797/leds.c, mt6797/leds_sw.h}`
- `drivers/misc/mediatek/aw9120/aw9120_led.c` at 859c6557a2 (2018-05-12).
  That is the stock driver as imported. Gemian rewrote it in August 2018;
  the rewrite keeps the same registers but is not used as the reference.
- `drivers/misc/mediatek/power/mt6797/upmu_common.c` and
  `include/mt-plat/mt6797/include/mach/upmu_hw.h` (MT6351 fields, k318).

### 1a. MTK "leds" framework (`mediatek,red` … `mediatek,lcd-backlight`)

`led_mode`: 0 NONE, 1 PWM, 2 GPIO, 3 PMIC, 4 CUST_LCM, 5 CUST_BLS_PWM.
For PMIC mode, `data` is the `mt65xx_led_pmic` enum: 1 = NLED_ISINK0,
2 = NLED_ISINK1.

| vendor node | name | led_mode | data | what it is | here |
|---|---|---|---|---|---|
| led0 | red | 3 PMIC | 1 | MT6351 ISINK0 | `red:status` |
| led1 | green | 3 PMIC | 2 | MT6351 ISINK1 | `green:status` |
| led2 | blue | 0 none | – | not fitted | – |
| led3 | jogball-backlight | 0 none | – | not fitted | – |
| led4 | keyboard-backlight | 0 none | – | not fitted | – |
| led5 | button-backlight | 0 none | – | not fitted | – |
| led6 | lcd-backlight | 5 BLS PWM | – | display backlight | untouched (already works) |

Vendor ISINK sequence for red and green (`mt_brightness_set_pmic`):
`RG_DRV_32K_CK_PDN=0`, `RG_DRV_ISINKn_CK_PDN=0`, `RG_DRV_ISINKn_CK_CKSEL=0`
(32 kHz), `ISINK_CHn_MODE=0` (PWM), `ISINK_CHn_STEP=0`, `ISINK_DIMn_DUTY=15`,
`ISINK_DIMn_FSEL=0` (1 kHz), then `ISINK_CHn_EN = level ? 1 : 0`. Any
non-zero level means on. `STEP=0` is 4 mA according to the vendor's own enum.
The "16mA" comment next to it is wrong.

Hardware blink (`mt_led_blink_pmic`, used through `blink_set`): the same
sequence with `DUTY = 32*on/(on+off)`, FSEL taken from a period table, and
`CHn_EN=1`.

MT6351 register fields used (from `upmu_hw.h`):

| field | register | bits |
|---|---|---|
| RG_DRV_32K_CK_PDN | TOP_CKPDN_CON0 0x023A | 3 |
| RG_DRV_ISINK0/1_CK_PDN | TOP_CKPDN_CON0 0x023A | 4 / 5 |
| RG_DRV_ISINK0/1_CK_CKSEL | TOP_CKSEL_CON0 0x025E | 2 / 3 |
| ISINK_DIM0/1_FSEL | ISINK0_CON0 0x0810 / ISINK1_CON0 0x0818 | 15:0 |
| ISINK_DIM0/1_DUTY | ISINK0_CON1 0x0812 / ISINK1_CON1 0x081A | 11:7 |
| ISINK_CH0/1_STEP | ISINK0_CON1 / ISINK1_CON1 | 14:12 |
| ISINK_CH0/1_EN | ISINK_EN_CTRL 0x0836 | 0 / 1 |
| ISINK_CH0/1_MODE | ISINK_MODE_CTRL 0x0838 | 15:14 / 13:12 |

The vendor never writes `ISINK_CHn_BIAS_EN` (EN_CTRL bit 8/9) or `CHOPn_EN`
(bit 4/5) for these two channels. Mainline `leds-mt6323` does set them on its
PMICs, but this port follows the vendor and leaves them alone. The probe
logs EN_CTRL so the value can be checked; see test step T2.

### 1b. AW9120: the cover LEDs (a separate path from 1a)

The lid/cover LEDs are not part of the MTK leds framework. They are driven
by an AWINIC AW9120 20-channel LED driver with its own vendor driver,
`aw9120_led.c`:

| item | value | source |
|---|---|---|
| bus / address | I2C_CHANNEL_3, 0x2C, 400 kHz | DWS `AW9120_LED`, `i2c_bus3` |
| controller | `i2c3: i2c@11014000` | vendor mt6797.dtsi (id 3) |
| pins | GPIO74 SCL3 / GPIO75 SDA3, mode 1 | DWS gpio74/75 |
| PDN (enable) | GPIO245, high = on | DTS `aw_pdn_high` / `aw_pdn_low` |
| power-up | PDN low, 5 ms, high, 5 ms | `aw9120_hw_on()` |
| ID | reg 0x00 = 0xB223, 5 tries 5 ms apart | `aw9120_i2c_probe()` |
| register format | 8-bit addr, 16-bit big-endian value; read = write addr + repeated-start read 2 | `i2c_write_reg` / `i2c_read_reg` |

Stock interface: `/proc/aw9120_operation "<LED> <r> <g> <b>"`, with LED 1..7
and levels 0..3. Each `aw9120_ledN()` does the following:
`GCR &= ~1` (LED module off), sets the 3 outputs' IMAX current code
(`level n -> code 2n`, so levels 1/2/3 are codes 2/4/6), sets the LER enable
and CTRS (1 = I2C control) bits, then `GCR |= 1` and `CMDR = 0xBFFF`
(SETPWMI to all channels with PWM 255).

Output map (from the IMAX/LER masks in `aw9120_led1..7`):

| vendor LED | outputs (R/G/B) | here |
|---|---|---|
| 1 | 1 / 2 / 3 | `{red,green,blue}:indicator-1` |
| 2 | 13 / 14 / 15 | `…:indicator-2` |
| 3 | 4 / 5 / 6 | `…:indicator-3` |
| 4 | 7 / 8 / 9 | `…:indicator-4` |
| 5 | 10 / 11 / 12 | `…:indicator-5` |
| 6 | 16 / 17 / 18 | `…:indicator-6` |
| 7 | 19 / 20 (two outputs) | `red:indicator-7`, `blue:indicator-7` |

LED7 is the caps-lock light. The stock probe turns output 20 on with
`aw9120_led7(0, 1, 0)` and the comment "开机打开大小写led蓝灯" ("at boot turn
on the caps-lock LED, blue"). The vendor's argument list calls output 20
"green", but the vendor's own comment and Gemian both say it is blue.

Physical positions are not in the vendor source. A third-party device test
(ixoo/gemini-pda-mainline `docs/hardware/aw9120-led.md`) reports the
following, with the device closed: five cover spots, left to right =
vendor LED 5, 4, 3, 2, 1; LED6 at the far right of the cover; LED7 inside,
in the strip left of Q. This still needs checking on this unit (T4).

The stock `/proc/aw9120_value` "1" (all on, IMAX 0x1111 = code 1) and "2"
(a 7-word SRAM breath program) are bulk test modes. Android's lights HAL
never used the AW9120. Gemian's `gemian-leds` drove it through
`/proc/aw9120_reg`.

## 2. What we do (mainline 6.6)

No existing mainline driver fits: 6.6 has no AW9120 driver, and
`leds-mt6323` covers MT6323/6331/6332 but not MT6351. The MT6351 here has no
MFD; its function drivers sit under pwrap and use the pwrap regmap. So both
drivers are new and small, and each one repeats the vendor register sequence.

### Vendor vs ours

| | vendor (3.18) | ours (6.6) | why |
|---|---|---|---|
| AW9120 interface | `/proc/aw9120_{value,reg,operation}`, mode 0777 | 20 LED class devices `<color>:indicator-<N>` | standard ABI; the `/proc` handlers were unsafe (unbounded `copy_from_user`, `sscanf` on user pointers) |
| AW9120 bring-up | PDN 5/5 ms, ID 0xB223 ×5 | same (`enable-gpios`) | – |
| AW9120 brightness | level 0..3 → IMAX code 0/2/4/6, PWM 255 | same (`max_brightness = 3`) | same current as stock |
| AW9120 write order | GCR off → IMAX/LER/CTRS → GCR on → CMDR 0xBFFF | same | – |
| AW9120 at probe | lights output 20 (caps LED blue, level 1) | all off | task: default off; weak battery. To match stock, add `default-state = "on"` to `led@14` |
| AW9120 GCR when all off | left on | left off | the LED module draws less current when off; config registers keep their values |
| AW9120 breath / test modes | `/proc/aw9120_value` 1/2 | not ported | test-only; the SRAM engine could become a `pattern` trigger later |
| AW9120 DT | DrvGen node from the DWS + platform node `mediatek,aw9120_led` for pinctrl | one `awinic,aw9120` I2C node with `enable-gpios` | mainline style |
| MT6351 names | `red`, `green` | `red:status`, `green:status` | mainline naming; userspace that expects `/sys/class/leds/red` needs the new names (or a udev symlink) |
| MT6351 brightness | on/off, 4 mA, duty 15, 1 kHz | same, `max_brightness = 1` | stock ignored the level |
| MT6351 blink | DUTY = 32·on/(on+off); FSEL from an 8-entry table | same DUTY (kept between 1 and 31); FSEL = period_ms − 1 | the vendor table maps 251–500 ms to FSEL 4 (5 ms) and ≤250 ms to 1 kHz, so short blinks did not blink. The vendor's own FSEL enum (ISINK_1HZ = 999 …) gives period = FSEL+1 ms |
| MT6351 first write | turns off the other ISINK EN bits (CH1..3) | turns off only its own CH0/CH1 at probe | do not touch channels we do not own |
| MT6351 BIAS/CHOP | not written | not written | follows the vendor |
| clocks after off | left ungated | left ungated | follows the vendor |
| suspend | no PM ops; LEDs keep state | same (no `LED_CORE_SUSPENDRESUME`) | a notification LED should stay lit in suspend |
| triggers | Android lights HAL | none by default | `CONFIG_LEDS_TRIGGERS` is off in this kernel (see below) |

### Triggers / blinking

`CONFIG_LEDS_TRIGGERS` (and `LEDS_TRIGGER_TIMER`, …) is not set in the
kernel config. That means there is no `trigger` attribute and no
`linux,default-trigger`, and `blink_set` cannot be reached from userspace
yet. This commit does not enable it on purpose. It changes `struct
led_classdev`, so every LED-using out-of-tree module (from any branch) has
to be rebuilt against the new config. Enable it in the next merged kernel
build together with `LEDS_TRIGGER_TIMER`, `…_PATTERN` and `…_DEFAULT_ON`,
then rebuild these modules. After that,
`echo timer > /sys/class/leds/red:status/trigger` uses the MT6351 hardware
blink.

### Side effect: I2C bus numbers

Enabling `i2c@11014000` adds one I2C adapter. Linux numbers the adapters in
probe order, so `i2c@1101c000` (AW9523B keyboard expander + NFC) moves from
`i2c-5` to `i2c-6`. Before:
`0=11007000 1=11008000 2=1100e000 3=11010000 4=11011000 5=1101c000`.
Kernel drivers do not care. A script that uses a fixed `i2c-5` would.
Nothing in this repo does: `gemini-gpu-poweron.sh` resolves its bus by
name.

## 3. Build

```
nix build .#packages.aarch64-linux.gemini-leds   # leds-aw9120.ko, leds-mt6351.ko
nix build .#packages.aarch64-linux.bootimg       # boot.img with the new DTB
```

Built artifacts (Windows `C:\gemini-install\leds\`):

| file | sha256 |
|---|---|
| `leds-aw9120.ko` | `2867a480ba5f5279a78802e1f96bc7ac5043a899e875c076e2661c0136de4d0e` |
| `leds-mt6351.ko` | `ac332f6bb68816e8d5465a1066bde12c0eb56f63ac1be51e5c09352552e80cab` |
| `boot-a53-sb-leds.img` (855c149 + this DTS) | `91d34f86e48b2eca0de68e613c5b8ced272af3b70bfff623f7680f89b06d4015` |
| `mt6797-gemini-pda.dtb` (the appended DTB) | `05913630b57921bdc94303924c0a2d6b8fb0774b147903093f6a6631cd076e54` |

The module build reported no compiler warnings (W=1). Every symbol the modules
import was checked against `/proc/kallsyms` of the running 6.6.157 kernel.

## 4. Test plan (user; needs root and a boot flash)

All steps are read/visual except the LED writes themselves. Keep currents at
the stock levels, which are at most code 6 = 21 mA per AW9120 output (level
3), and 4 mA for the PMIC pair. The battery is weak, so do not leave many
outputs on.

T0. Flash the boot image from this branch. It is the a53-sb kernel plus
the new DTB. Install the modules:
```
sudo install -D -m644 leds-aw9120.ko /lib/modules/6.6.157/extra/leds-aw9120.ko
sudo install -D -m644 leds-mt6351.ko /lib/modules/6.6.157/extra/leds-mt6351.ko
sudo depmod -a
```
Reboot. Both modules autoload via their OF aliases.

T1. Probe check:
```
dmesg | grep -i -E 'aw9120|mt6351-leds|leds-'
ls /sys/class/leds/
ls /sys/bus/i2c/devices/        # expect a new N-002c
```
Expected: `AW9120 (ID 0xb223), 20 outputs`, `ISINK_EN_CTRL 0x.... at probe`,
20 `*:indicator-*` entries plus `red:status` and `green:status`.
If the ID fails, check `i2cdetect -y -r <bus of 11014000>`.

T2. PMIC pair, one at a time:
```
echo 1 | sudo tee /sys/class/leds/red:status/brightness;   sleep 3
echo 0 | sudo tee /sys/class/leds/red:status/brightness
echo 1 | sudo tee /sys/class/leds/green:status/brightness; sleep 3
echo 0 | sudo tee /sys/class/leds/green:status/brightness
```
Note where each LED is. If nothing lights, report the EN_CTRL value from T1.
Bits 8/9 are BIAS_EN, and the vendor relied on them being set already.

T3. AW9120, one output at a time at level 1 (code 2, about 7 mA):
```
for l in /sys/class/leds/*:indicator-*; do
  echo "$l"; echo 1 | sudo tee "$l/brightness" >/dev/null; sleep 2
  echo 0 | sudo tee "$l/brightness" >/dev/null
done
```
For each name, write down the position and colour actually seen.

T4. Check the positions against §1b (five cover spots, left to right
LED 5,4,3,2,1; LED6 far right; LED7 inside, left of Q, red/blue). Fix the
`color` in the DTS if a colour is swapped.

T5. Levels: `echo 3 > …/red:indicator-1/brightness` (code 6, stock maximum),
then 2, then 1. Brightness should step up.

T6. Suspend: light `blue:indicator-7` and suspend. It should stay lit
(no PM ops), and after resume the other LEDs should still work.

T7. Module unload: `sudo rmmod leds_aw9120 leds_mt6351` turns everything
off.

Rollback: remove the two `.ko` files and run `depmod -a`. Then flash the
previous `boot-a53-sb.img`. With the new DTB but no modules, the only change
is the extra `i2c@11014000` adapter.
