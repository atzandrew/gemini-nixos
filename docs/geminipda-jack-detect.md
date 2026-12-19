# Headset jack detection (MT6351 ACCDET) — 2026-12-14

Status: **built, not tested on the device.** Module
`kernel/modules/mt6351-accdet` (`nix build .#packages.aarch64-linux.mt6351-accdet`),
DT node in the delta DTS (takes effect with the next boot image; the module
works without it). Base: branch `mt6797-a53-sb` (855c149), kernel 6.6.157.

Before this, the kernel had no jack detection. Speakers and the 3.5 mm jack
are electrically in parallel (docs/audio.md), so the user switches the sink by
hand (`gemini-speakerd`, docs/desktop-plumbing.md §Speakers).

## What the stock kernel does

The source is gemian/gemini-linux-kernel-3.18, specifically
`drivers/misc/mediatek/accdet/mt6797/accdet.c` + `reg_accdet.h` and
`drivers/misc/mediatek/power/mt6797/pmic_irq.c`.

- The stock defconfigs (`aeon6797_6m_n_defconfig` and `_debug`, `_halium`,
  `_hybris`) set `CONFIG_MTK_ACCDET=y` and **`CONFIG_ACCDET_EINT_IRQ=y`**.
  The plug is detected by the MT6351's own **ACCDET EINT** comparator, inside
  the PMIC. The AP pin that the board DTS and DWS also describe (GPIO92 =
  EINT15, `accdet_pins_eint_as_int`, DWS level-low, debounce 256 ms, pull-up)
  is used only by the other variant, `CONFIG_ACCDET_EINT`, and is not used on
  this board. This matters on mainline: AP EINT delivery on MT6797 does not
  work yet (blocker B-11), but nothing here needs it.
- The events reach Linux as the PMIC interrupt: INT_STATUS0 bit 12 = ACCDET
  (the A/B comparator state changed) and bit 13 = ACCDET_EINT (plug edge).
  The path is pwrap EINT → `pmic_thread` → `pmic_int_handler()`, which calls
  the callbacks (both are `accdet_irq_handler()`) and then W1C-clears the
  bit.
- Flow:
  - **Plug-in EINT**: flip the EINT polarity, set the debounce for plug-out,
    start a 6 s timer, then in a work item run `accdet_init()` (PMIC ACCDET
    reset, PWM/debounce setup, MIC bias 1 at vref 7 + bit 7) and enable the
    ACCDET unit with the MIC-bias PWM.
  - **ACCDET IRQ**: `check_cable_type()` reads the A/B state (ACCDET_CON14
    bits 7:6). AB=01 means a headset with mic, AB=00 means 3-pole headphones
    (or a held button). It then reports through the `h2w` switch.
  - **3-pole**: after 6 s, `disable_micbias` turns the ACCDET unit off again
    to save power.
  - **Buttons**: a headset in the MIC_BIAS state that goes to AB=00 reads the
    AUXADC ACCDET channel and compares it to the 3-key thresholds:
    <80 mV PLAYPAUSE, <220 mV VOLUMEUP, <400 mV VOLUMEDOWN.
  - **Plug-out EINT**: disable the unit and report NO_DEVICE.

## Vendor vs ours

| Item | Stock 3.18 (Android) | Mainline 6.6 (this change) | Why different |
|---|---|---|---|
| Detection mode | `CONFIG_ACCDET_EINT_IRQ` (PMIC ACCDET EINT) | same mode, same register sequence | — |
| Plug pin | PMIC ACCDET pin; GPIO92/EINT15 in DTS but unused | same; GPIO92 not claimed | — |
| Interrupt delivery | PMIC INT → pwrap EINT → `pmic_thread` → INT_STATUS0 bit 12/13 callbacks | delayed work **polls ACCDET_IRQ_STS (0x0F5E) every 100 ms** (`poll_ms`) and runs the same `accdet_irq_handler()`; then W1C INT_STATUS0 bits 12/13 | No PMIC IRQ path in mainline on MT6797 (same reason `mt6351-keys` polls). The hardware debounce is still the vendor's (256 ms in / 1 ms out), so polling adds ≤100 ms. |
| INT_CON0 bits 12/13 | set in `accdet_init()` | same | Kept so the latches behave as on stock; `mt6797-suspend` saves and restores INT_CON0 as a whole, so it keeps them. |
| Register values | DTS `headset-mode-setting = <0x500 0x500 1 0x1F0 0x800 0x800 0x20>`, `accdet-mic-vol = 7`, `accdet-mic-mode = 1`, 3-key `<0 80 220 400>` | identical (DT node with the vendor property names; the same values are built-in defaults when there is no DT node) | — |
| EINT debounce | `EINT_IRQ_DE_IN` 0x60 (256 ms) / `DE_OUT` 0x00 | same | — |
| EINT polarity | `accdet_eint_type = IRQ_TYPE_LEVEL_LOW` | same; optional DT bool `mediatek,eint-level-high` | — |
| Reporting | `switch` class `h2w` (0 none / 1 headset / 2 headphone) + input "ACCDET" with 4 keys | input device **"ACCDET"** with `SW_HEADPHONE_INSERT`, `SW_MICROPHONE_INSERT` + the same 4 keys; **phantom ALSA jack** kctls `Headphone Jack` and `Headset Mic Jack` on card `mt6797-mt6351`; sysfs `state` (h2w numbers) | Mainline has no `switch` class. ALSA jack kctls are what PipeWire/PulseAudio read for port availability. The jack is "phantom" so that it adds no second input device. |
| Wake locks | 4 `wake_lock`s | 2 wakeup sources (`accdet irq wakelock`, `accdet timer wakelock` 7 s) | Mainline API. |
| AUXADC offset for keys | from PMIC OTP (`pmic_Read_Efuse_HPOffset(3)`, which writes the efuse read engine) | `auxadc_offset_mv` module param, default 0 | Kept out on purpose: the efuse engine sequence writes several PMIC control registers. Only the key thresholds depend on it. |
| Busy waits | unbounded spins (`AUXADC ready`, IRQ clear) | bounded (20 × ≤1 ms; 50 × 20 ms; 400 µs as vendor) | Avoid hangs. |
| ioctl `/dev/accdet`, debug thread, call-state attrs | present | dropped; read-only sysfs `registers` dump | Only the Android audio HAL used them. |
| Pin-swap (FSA8049/TS3A225E), 5-pole, 4-key, pin recognition | compiled out in stock config | not ported | Off on stock. |
| rmmod | never removed | IRQ enables off, unit off, clock gated (vendor `CONFIG_ACCDET_EINT` disable sequence) | Lets the module be unloaded during testing. |
| Instantiation | `mediatek,mt6797-accdet` node in the SoC dtsi | `mediatek,mt6351-accdet` under `&pwrap` (pwrap regmap, like mt6351-sound/-keys/-rtc). If the module finds no node (today's boot image), it creates the device under pwrap itself. | Mainline pattern for MT6351 children here; insmod-only test. |

### Things to watch (from reading the vendor code)

- `accdet_init()` resets the ACCDET block (TOP_RST_CON0 bit 4) right after
  the plug-in EINT. The vendor does this too, after it has flipped the EINT
  polarity bit (ACCDET_CON12 bit 15). If plug-out is never detected, check
  that bit in `registers` after plug-in. It should be 1 with the default
  low polarity.
- The mainline codec `mt6351.c` "Mic Bias 1" DAPM event clears
  AUDENC_ANA_CON10 bits 7-8 and, on power-down, sets vref to 0. That is the
  register the ACCDET MIC bias uses (vendor ORs `7<<4 | 0x80`). After
  recording from the headset mic, the mic-bias voltage for key detection can
  drop until the next plug-in (each plug-in runs `accdet_init()` again).
  Plug detection is not affected. If keys misbehave after recording, this is
  the first suspect. The fix would belong in the codec or machine driver and
  was not done here (out of scope).
- In system suspend the poll stops. The stock kernel wakes on the PMIC INT
  instead. A plug or unplug while suspended is picked up on resume (the
  hardware latches it). There is no wake from the jack until the PMIC INT is
  wired (docs/power-sleep.md "Deep sleep" item 1).

## How userspace can use it (not changed in this task)

- **PipeWire / WirePlumber (ACP)**: the `Headphone Jack` kctl matches
  `[Jack Headphone]` in the ACP paths, so the Headphones port becomes
  "available" on plug and the Speaker port "not available". WirePlumber then
  normally switches the port on its own, which sets `Speaker Switch` off
  through the existing DAPM pin (docs/audio.md). On the NixOS image the
  virtual `gemini_speakers` sink and `gemini-speakerd` sit on top
  (desktop-plumbing.md). The natural next step is for `gemini-speakerd` to
  follow `SW_HEADPHONE_INSERT` or the ALSA jack and set the default sink.
  If port auto-switching gets in the way, load the module with
  `alsa_jack=0`: only the input device is created.
- **Input switch**: `libinput`/`evtest` show `SW_HEADPHONE_INSERT` and
  `SW_MICROPHONE_INSERT` on "ACCDET". A daemon can read the current state
  with `EVIOCGSW` (`evtest --query /dev/input/eventN EV_SW SW_HEADPHONE_INSERT`).
- **Keys**: KEY_PLAYPAUSE, KEY_VOLUMEUP/DOWN and KEY_VOICECOMMAND arrive as
  normal key events. The desktop's media keys handle them.

## Test plan (user, on the device; root needed)

Nothing below was run. Only read-only SSH was used during development. The
current DTB has no accdet node, so the module instantiates itself.

1. Copy the module: `scp mt6351-accdet.ko mostic@172.30.1.48:~/`, then as
   root: `insmod ~/mt6351-accdet.ko` (optional: `poll_ms=100 alsa_jack=1`).
2. Expect in `dmesg | grep -i accdet`: `no DT node, instantiated under
   pwrap`, the settings line `pwm 500/500 deb0 800 deb1 800 deb3 20
   mic_vol 7 mode 1 keys 80/220/400 (built-in vendor defaults...)`,
   `jack controls on card 'mt6797-mt6351'`, `ACCDET (PMIC EINT mode) up`,
   `cable type: No_device`.
3. `cat /sys/bus/platform/devices/mt6351-accdet/registers` (with the DT node:
   `/sys/bus/platform/devices/1000d000.pwrap:mt6351-accdet/`): note
   0x0F48 (CTRL, bit 2 = EINT_EN), 0x0F5E (IRQ_STS), 0x0F64 (EINT_CTL),
   0x02C2 (INT_CON0 bits 12/13).
4. `evtest` → pick "ACCDET". `amixer -c0 contents | grep -A2 Jack` shows
   `Headphone Jack` and `Headset Mic Jack` = off.
5. Plug in **3-pole headphones**. After ~0.3-0.5 s: `SW_HEADPHONE_INSERT 1`,
   `SW_MICROPHONE_INSERT 0`, dmesg `cable type: Headset_no_mic`,
   `cat .../state` = 2, `Headphone Jack` = on.
6. Unplug: both switches 0, `No_device`, state 0. Repeat about 10 times,
   both quickly and slowly.
7. Plug in a **4-pole headset with mic**: both switches 1,
   `Headset_mic`, state 1, `Headset Mic Jack` = on.
8. Buttons (stretch goal): press the middle button and volume +/- if
   present. evtest should show KEY_PLAYPAUSE / VOLUMEUP / VOLUMEDOWN press
   and release. For the voltage, `echo 'module mt6351_accdet +p' >
   /sys/kernel/debug/dynamic_debug/control` and read `MIC voltage N mV`. If
   a key comes out wrong, compare against the 80/220/400 mV thresholds and
   try `auxadc_offset_mv`.
9. Plug in a headset **before** `insmod` (or boot with it in): the
   level-triggered EINT must report it right after load.
10. Audio check: play to the jack with the headset in and out. The sound
    must not change compared with before (the module does not touch
    routing). With PipeWire running, see whether the Headphones port becomes
    selected by itself (expected with `alsa_jack=1`).
11. `rmmod mt6351_accdet`: no oops, jack kctls gone, `registers` no longer
    exists.
12. Power: the poll is a single pwrap read every 100 ms. Compare idle
    current with and without the module if desired (gauge A/B, short).

To load the module at boot later: install it to
`/lib/modules/6.6.157/extra/` and run `depmod -a`. With the DT node from
this branch in a future boot image it autoloads by modalias (`of:...
mediatek,mt6351-accdet`). Without the node, add `mt6351-accdet` to
`modules-load.d`.

## Files

- `devices/planet-geminipda/kernel/modules/mt6351-accdet/` — driver,
  Kbuild, light-build `default.nix` (also builds the DTB as a compile
  check).
- `flake.nix` — `packages.aarch64-linux.mt6351-accdet`.
- `delta/arch/arm64/boot/dts/mediatek/mt6797-gemini-pda.dts` — the
  `&pwrap { mt6351-accdet }` block after the audio section.
