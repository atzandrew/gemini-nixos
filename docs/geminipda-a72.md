# A72 (B) cluster: suspend/resume and SB0119 clocks (2026-12-14)

Branch `mt6797-a72` (on `mt6797-a53-sb` 855c149). Built, **not yet run on
the device**. Kernel-side only; one userspace line has to go (see
"Userspace change"). Vendor reference: gemian/gemini-linux-kernel-3.18
(`arch/arm64/kernel/psci.c`, `drivers/misc/mediatek/base/power/mt6797/`
`mt_cpufreq.c`, `mt_idvfs.c`, `mt_dcm.c`, `mt_hotplug_strategy_*`).

## 1. Why the A72s stay offline after the first suspend

### Evidence
- Journal, every suspend on 2026-12-14 (boots -6, -5, -2):
  `gemini-suspend-prep: ready: A72s off, ...` before `PM: suspend entry
  (deep)`; `Disabling non-boot CPUs` kills only CPU1-7; after resume
  `Enabling non-boot CPUs` boots only CPU1-7 and the script logs
  `resumed: ... cpus 0-7`. The A72s never come back until a reboot
  (boot 0, no suspend yet: `online` = 0-9).
- `/usr/local/sbin/gemini-suspend-prep pre` offlines cpu9 and cpu8 on
  purpose: "A72s (cpu8/9) offline for good: CPU_ON(8) hangs after SPM
  sleep." `post` does not online them. Same note in the `mt6797-suspend`
  module header ("cpu8/9 offline (CPU_ON(8) hangs after SPM sleep)").
- `mt6797-cl2-power.c` (before this branch) ran the cluster power-on
  sequence once, in probe, and said so: "Not handled (yet): re-powering
  the cluster after BOTH A72s were taken offline (ATF may tear the cluster
  down on the last CPU off)."
- `docs/spm-sleep.md` (VPROC2 sections) and `mt6797-suspend`
  `bucks_down()`: with both A72s offline the SPM reads EXT_BUCK_ISO
  0x10006290 bit1 **set** and 0x10006218 bit0 **clear**, i.e. ATF's
  last-CPU path isolated the cluster and undid step 1 of the power-on
  sequence. (Read by the module on every suspend; it gates the VPROC2
  sleep voltage on exactly that.)

### Root cause
The A72 cluster's external buck (DA9214 BUCKB = VPROC2), the cluster
isolation and the A72 SRAM LDO are **not** handled by ATF's PSCI CPU_ON.
The vendor kernel brings them up itself before **every** first-A72 CPU_ON
and down after **every** last-A72 kill (vendor `psci.c`):

```
cpu_psci_cpu_boot(8|9):  if (!g_cl2_online) cpu_power_on_buck(cpu, 1);  then CPU_ON
cpu_psci_cpu_kill(8|9):  AFFINITY_INFO == OFF && !g_cl2_online -> cpu_power_off_buck()
```

Ours did it once at probe. After both A72s are off (the suspend script, a
sysfs offline, or `freeze_secondary_cpus`), ATF has torn the cluster down,
and the next plain CPU_ON goes into an isolated cluster: it hangs. That is
the "CPU_ON(8) hangs after SPM sleep"; SPM sleep itself is not needed for
it (any offline of both A72s followed by an online does the same). The
userspace workaround then kept them offline for good.

## 2. Vendor vs ours

| Step | Vendor 3.18 | Before (855c149) | Now (`mt6797-a72`) |
|---|---|---|---|
| First A72 CPU_ON | `cpu_power_on_buck(cpu,1)`: SPM 0x218\|=1, dummy read 0x102224a0, PWRAP_SPI latch, DA9214 BUCKB on + 1 ms, EXT_BUCK_ISO &= ~3, unlatch, 240 us, SRAM LDO 1.1 V, 240 us | same, **once at probe** | same, from the PSCI CPU_ON hook, **every** first-A72 CPU_ON |
| After CPU_ON | MP2 sync DCM on; `BigiDVFSEnable_hp()` | — | — (see "Not done") |
| Last A72 kill | `BigiDVFSDisable_hp()`, MP2 DCM off, AFFINITY_INFO OFF → `cpu_power_off_buck()`: BUCKB off, `BigiDVFSSRAMLDODisable()` (empty in vendor) | nothing (rail stays on) | AFFINITY_INFO OFF hook → BUCKB off if the SPM shows the cluster isolated (`rail_off=1`, default) |
| System suspend | freeze/thaw_secondary_cpus through the same hooks (vendor I2C works there) | userspace offlines cpu8/9 for good | cl2-power offlines the A72s at `PM_SUSPEND_PREPARE`, onlines them at `PM_POST_SUSPEND` (full sequence); hooks never touch I2C inside suspend |
| SRAM LDO | 1.1 V at power-on; then `set_cur_volt_sram_b()` tracks VPROC2 (+100 mV, ≤ 300 mV, 1.0..1.2 V) | fixed 1.1 V | `vsram_b` regulator (cl2-power), tracked by mediatek-cpufreq with the same rule; power-on sets VPROC2 + 100 mV (= 1.1 V at 1.0 V) |
| B rate | `adjust_armpll_dds()`: VPROC2 ≥ OPP9 voltage, mux → MAINPLL, SMC 0xC20003B8 (MHz), mux → ARMPLL, restore V | same clock path, fixed 1.000 V | same; intermediate voltage = OPP9 (1495 MHz) = 1.000 V |
| VPROC2 | DA9214 BUCKB per OPP (B_SB0119) | fixed 1.000 V | per OPP (B_SB0119), DA9214 via da9211-regulator |
| Online re-tune | `CPU_ONLINE` first B CPU → BOOST_B idx | — | cpufreq_online re-targets ("unlisted frequency" → OPP) |
| B on FHCTL | no (ATF only) | no | no |

### Not done (and why)
- **iDVFS** (`BigiDVFSEnable_hp/Disable_hp`, SMC 0xC20003B0/B1): the
  vendor's hardware closed-loop DVFS needs the PTP/EEM eFuse init we don't
  have; we use the vendor's non-iDVFS clock path (SETFREQ) like before.
- **MP2 sync DCM** (0x10222274): we have no DCM at all (also not at
  boot); it is a clock-gating power saving, not needed to run.
- **CPU_ON via freeze/thaw in suspend:** mainline I2C adapters are
  suspended in `suspend_noirq`, before `freeze_secondary_cpus()`, and
  cpufreq would re-tune the cluster through I2C during thaw. Hence the
  PM notifier. If an A72 is somehow still online at freeze time, the
  hooks leave the rail on and re-power with the vendor `hotplug=0`
  variant (MMIO + SMC only).
- **338 / 676 MHz** (vendor idx 15/14): need CKDIV /2 or posdiv /4
  through ATF; untested, left `disabled`.
- Vendor SRAM-LDO-disable is a no-op; ours does nothing either.

## 3. Clocks: B_SB0119, TT

How our delta changes the B rate (unchanged, checked): `mediatek-cpufreq`
→ `cpu_b_sel` mux → MAINPLL (`CLK_MISC_CFG_0[5:4]` handled), `armpll_b`
`set_rate` = SMC 0xC20003B8 with **output** MHz (ATF picks PCW/posdiv),
readback via 0xC200035F; refuses (-EBUSY) while the A72s run from the
PLL, -EAGAIN with no A72 online, clamps 250..2587 MHz (TT OPP0). No
MCU FHCTL for B (vendor: none either). New: VPROC2 + vsram_b are set
around it by mediatek-cpufreq (vendor order: raise V first, lower after).

| idx | MHz | VPROC2 | CCI (≥ B/2) | state |
|---|---|---|---|---|
| 0 | 2587 (TT) | 1.200 | 988 (cap) | turbo |
| 1 | 2431 (TT) | 1.170 | 988 (cap) | turbo |
| 2 | 2327 | 1.160 | 988 (cap) | turbo |
| 3 | 2262 | 1.150 | 988 (cap) | turbo |
| 4 | 2223 | 1.140 | 988 (cap) | turbo |
| 5 | 2158 | 1.130 | 988 (cap) | turbo |
| 6 | 2093 | 1.110 | 988 (cap) | turbo |
| 7 | 1885 | 1.080 | 975 | turbo |
| 8 | 1677 | 1.040 | 845 | turbo |
| 9 | 1495 | 1.000 | 754 | on |
| 10 | 1378 | 0.980 | 754 | on |
| 11 | 1131 | 0.930 | 611 | on |
| 12 | 1001 | 0.900 | 611 | on |
| 13 | 845 | 0.880 | 611 | on |
| 14 | 676 | 0.850 | 611 | disabled |
| 15 | 338 | 0.800 | 611 | disabled |

- Vendor source: `CPU_DVFS_FREQn_B_SB0119` / `CPU_DVFS_VOLTn_VPROC2_SB0119`,
  TT override in `mt_cpufreq.c` (`is_tt_segment && CPU_LEVEL_1`: idx 0/1 =
  2587000/2431000 kHz). Sign-off voltages, not EEM-lowered.
- Every OPP has `clock-latency-ns = 500000`; turbo points are off until
  `/sys/devices/system/cpu/cpufreq/boost` = 1 **and** `scaling_max_freq`
  is raised (enabling boost keeps the current max).
- Change vs 855c149: 845..1495 MHz now run at their vendor voltages
  (0.88..1.00 V) instead of a fixed 1.000 V.
- DLPT (`mt6797-dlpt`) caps policy8 through freq_qos: unchanged and
  compatible; the policy object survives A72 offline/online.
- Boot order: mediatek-cpufreq now waits for `vsram_b` (cl2-power probe),
  so all cpufreq policies appear when cl2-power has onlined cpu8/9.

## 4. Userspace change (needed for goal 1)

`/usr/local/sbin/gemini-suspend-prep pre` still offlines the A72s:

```
echo ff > /sys/devices/virtual/workqueue/cpumask
for c in 9 8; do echo 0 > /sys/devices/system/cpu/cpu$c/online 2>/dev/null; done
```

With this kernel the `for c in 9 8` line must go (the kernel takes the
A72s down at PM_SUSPEND_PREPARE and up at PM_POST_SUSPEND itself);
otherwise the kernel finds them already offline and leaves them so. Keep
the `echo ff` line (unbound workqueues off the A72s for the suspend; the
`99-gemini-a72-workqueue` udev rule sets 300 again when cpu9 comes back
online). Change the "A72s off" wording of the "ready" log. Not done here
(the device is read-only for this session).

## 5. Test plan (step by step, stop at the first problem)

Battery is weak (a 10-core load browned it out): **never load the A72s on
battery, never run all 10 cores loaded.** Clock/voltage steps on the
charger only, short. Suspend tests need battery (the script refuses
suspend on external power): keep them short, A72s idle, battery ≥ 60 %.

Fallbacks without reflashing (kernel command line / sysfs):
`mt6797_cl2_power.rail_off=0` (keep VPROC2 on after the last A72, the old
behaviour), `mt6797_cl2_power.suspend_offline=0` (don't touch the A72s
around suspend). Old image: `boot-a53-sb` (855c149).

- **T0 boot (charger).** `dmesg | grep -E "cl2-power|cpu8|vsram|mtk-cpufreq"`:
  `VPROC2 on, latch window ~1300 us`, `cluster powered ... SRAM LDO 1100000
  uV`, `cpu8 online: 0`, `cpu9 online: 0`, `cpu8: rails switched by the
  cluster power driver`. `cat /sys/devices/system/cpu/online` = 0-9.
  `/sys/devices/system/cpu/cpufreq/policy8/scaling_available_frequencies`
  = 845000..1495000, `scaling_boost_frequencies` = 1677000..2587000,
  `scaling_max_freq` = 1495000. `/sys/class/regulator/*/name` has
  `vsram_b`; vproc2 `microvolts` 880000 at idle, vsram_b 1000000.
- **T1 hotplug, one cycle (charger, idle).** `echo 0 > cpu9/online; echo 0 >
  cpu8/online` → dmesg `CPU8 killed`, `last A72 off: VPROC2 off (0)`.
  `echo 1 > cpu8/online` → `VPROC2 on`, `cluster powered`, CPU8 booted;
  then cpu9. Check `cpumhz` on cpu8/9 and policy8 `scaling_cur_freq`.
  Then 3 more cycles. If CPU_ON hangs: reboot with `rail_off=0` and repeat
  (tells rail-off apart from the re-power sequence).
- **T2 suspend (battery ≥ 60 %, A72s idle, after the §4 script change).**
  One 30 s suspend: dmesg `suspend: cpus 8-9 offline`, after wake
  `resume: cpu8 online: 0`, `resume: cpu9 online: 0`; script logs
  `cpus 0-9`. Then 2 min, then 5 min. Compare the sleep current with
  `docs/spm-sleep.md` (VPROC2 now off instead of 0.30 V: about the same).
- **T3 normal OPPs (charger, 1 A72 loaded, ≤ 60 s).** `taskset -c 8` one
  busy loop; schedutil should go 845 → 1495; watch vproc2 (1.000 V at
  1495), vsram_b (1.100 V), temperature, dmesg errors. Then idle: back
  to 845 / 0.88 V / 1.0 V.
- **T4 turbo, one step at a time (charger only, 1 A72 loaded, ≤ 60 s per
  step, stop above 80 °C or on any error).** First pin the A53s:
  policy0 `scaling_max_freq` 1118000, policy4 1352000 (they also have
  turbo points). `echo 1 > /sys/devices/system/cpu/cpufreq/boost`, then
  policy8 `scaling_max_freq` 1677000 → load 60 s → check cpumhz ≈ 1677,
  vproc2 1.04 V, vsram_b 1.15 V, temp → next: 1885000, 2093000, 2158000,
  2223000, 2262000, 2327000, 2431000, 2587000. Back to 1495000 and
  `boost` 0 at the end. Two A72s loaded only after one passes the step,
  again one step at a time; never together with A53 load.
- Not covered: long soak, thermal throttling at the top points
  (cooling map is still the 85 °C trip), EEM voltage lowering.

## 6. Artifacts

See the "Build" section appended after the build (image path + sha256).

### Build (2026-12-14 20:20)
- `nix build .#packages.aarch64-linux.bootimg` at code commit 38a59f6
  (this doc is the only later change): EXIT 0, no warnings in the changed
  files (psci.c, mt6797-cl2-power.c, mediatek-cpufreq.c).
- `C:\gemini-install\a72\boot-a72.img` (11454464 bytes), sha256
  `610da6864101bf5bc8ba39bea370040b85c9ea5c1fc46b59132c0e9cb54409cc`
  (also in `SHA256SUMS` next to it). Kernel config unchanged (modules
  stay compatible with the a53-sb tree; vermagic 6.6.157).
- Built DTB checked: cluster2 has 9 `turbo-mode` OPPs, only 338/676
  `disabled`; cpu@200/cpu@201 carry `proc-supply` + `sram-supply`;
  `vsram_b` / `mt6797-cl2-power` node present.
- After flashing, check `ls /proc/device-tree/cpus/cpu@200/` lists
  `sram-supply` (the right image is on).
