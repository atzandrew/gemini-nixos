# Gemini PDA motion and light/proximity sensors (IIO)

Status (2026-12-14): **built, not tested on the device.** Branch `gemini-sensors`,
based on `mt6797-a53-sb` (855c149, kernel 6.6.157).

## What the stock firmware has

Sources, all read-only:

- the stock Android 8.1 DTB appended to this unit's boot partition
  (Gemini-8.1-Planet-04162019-V2), decompiled;
- the Gemini 3.18 vendor kernel (gemian/gemini-linux-kernel-3.18):
  `arch/arm64/configs/aeon6797_6m_n_defconfig`, `arch/arm64/boot/dts/aeon6797_6m_n.dts`,
  `drivers/misc/mediatek/dws/mt6797/aeon6797_6m_n.dws`, and the drivers in
  `drivers/misc/mediatek/{accelerometer,gyroscope,alsps,hwmon}`.

Sensor drivers the stock kernel builds (`aeon6797_6m_n_defconfig`):

| Option | Driver | Chip |
|---|---|---|
| `CONFIG_MTK_LSM6DS3A_NEW`, `CONFIG_MTK_LSM6DS3G_NEW` | `accelerometer/lsm6ds3-new`, `gyroscope/lsm6ds3-new` | ST LSM6DS3 |
| `CONFIG_MTK_BMI160_ACC`, `CONFIG_MTK_BMI160_GYRO` (+ `MTK_BMI160_STC` step counter) | `accelerometer/bmi160_acc`, `gyroscope/bmi160_gyro` | Bosch BMI160 |
| `CONFIG_MTK_STK3X1X_NEW` | `alsps/stk3x1x-new` | Sensortek STK3x1x |

No magnetometer, barometer or humidity driver is built, even though the DT
lists `cust_mag` (MMC3530KJ), `cust_baro` (BMP280) and `cust_hmdy` (HTS221).

The stock kernel uses MTK "auto detect": it builds two IMU drivers and keeps
the one whose WHO_AM_I / CHIP_ID check passes. Both 6-axis parts sit on
**vendor I2C channel 1 = i2c@11008000** (our `&i2c1`, Linux `i2c-1`), 400 kHz.

### Addresses

The stock DT nodes are `gsensor@6a` / `gyro@6b` (LSM6DS3 driver binds
`mediatek,gsensor` / `mediatek,gyro`), `gsensor_bmi160@68` / `gyro_bmi160@69`
and `alsps@48`. The DT addresses are not what the drivers use:

- `lsm6ds3-int.c` and `lsm6ds3_gy.c` set `client->addr = 0x6B` in probe,
  WHO_AM_I (0x0F) must read 0x69;
- `bmi160_acc.c` and `bmi160_gyro.c` set `client->addr = 0x69` in probe,
  CHIP_ID (0x00) must read 0xD0, 0xD1 or 0xD3;
- `stk3x1x.c` uses the DT address 0x48 and accepts any PID (reg 0x3E) whose
  high nibble is 0x1, 0x2 or 0x3 (named: STK3310SA 0x17, STK3311SA 0x1E,
  STK3311WV 0x1D).

So the real chip addresses are LSM6DS3 0x6B, BMI160 0x69, STK3x1x 0x48. The
dws I2C table agrees for the ALS/PS (0x48) and BMI160 gyro (0x69).

### Interrupts and pins (dws + stock DTB)

| Signal | Pin | EINT | dws | Stock use |
|---|---|---|---|---|
| ALS/PS INT | GPIO88 | EINT11 | "ALS", level, active-low, no debounce | `alspspincfg`: GPIO88 in EINT11 function (pinmux 0x5801), pull-up. `polling_mode_ps = 0` (proximity on the interrupt), `polling_mode_als = 1` (ALS polled) |
| Gyro INT | GPIO65 | EINT4 (dws "GYRO") | level, active-low | `gyropincfg`: GPIO65 in **GPIO** function (0x4100), pull-down. The IMU drivers are polled by the MTK sensor HAL; the pin is not used as an interrupt |
| GSE_1 | GPIO63 | EINT2 | level, active-low | node only, not wired to a built driver |

### Orientation (`direction`)

| Chip | Stock `direction` | `hwmsen_get_convert` map[] entry | Meaning (out = Android axes) |
|---|---|---|---|
| LSM6DS3 (acc + gyro) | 6 | sign {1,-1,-1}, map {0,1,2} | x = x, y = -y, z = -z |
| BMI160 (acc + gyro) | 7 | sign {-1,-1,-1}, map {1,0,2} | x = -y, y = -x, z = -z |

(`out[map[i]] = sign[i] * raw[i]`, `hwmon/hwmsen/hwmsen_helper.c`.)

### STK3x1x init values (stock `stk3x1x_init_client`)

PSCTRL 0x31 (PS persist 4, gain 64x, IT 0.391 ms), ALSCTRL 0x39 (ALS persist 1,
gain 64x, IT 50 ms), LEDCTRL 0xFF (100 mA IRDR, 64/64 duty; `& 0x3F` on the SA
parts 0x17/0x1E), WAIT 0x07 (50 ms). PS thresholds high 50 / low 40.

## Which chip this unit has

Not determined yet. The phone's `/dev/i2c-*` is `root:i2c` and the user
session has no access, nothing on the bus is bound at 0x48/0x69/0x6B today,
and there is no stock Android dmesg of this unit in the working copies. The
mainline setup therefore keeps the stock "auto detect" behaviour: both IMU
nodes are present and whichever chip is absent fails its ID check. The first
boot's dmesg says which one it is (see test plan); after that the absent
node may be set to `status = "disabled"`.

## Mainline (this branch)

Files:

- `kernel/delta/arch/arm64/boot/dts/mediatek/mt6797-gemini-pda-sensors.dtsi`
  (new; included from `mt6797-gemini-pda.dts` right after the `&i2c1` block);
- `kernel/delta/drivers/iio/light/stk3310.c` (6.6.157 file + vendor rules,
  see below);
- `kernel/config`: `BMI160_I2C=m`, `IIO_ST_LSM6DSX=m`, `STK3310=m` (+ the
  promptless `BMI160`, `IIO_ST_LSM6DSX_I2C/_SPI`). `IIO_BUFFER`,
  `IIO_TRIGGER`, `IIO_KFIFO_BUF` and `IIO_TRIGGERED_BUFFER` already resolve
  to `y` in the base build (selected by the built-in HID sensor support), so
  the resolved kernel config differs from `mt6797-a53-sb` only by these
  three drivers: the built-in kernel is unchanged and the existing modules
  stay compatible.

| | Stock (Android 8.1, 3.18) | Mainline (this branch) |
|---|---|---|
| Bus | i2c@11008000 (ch. 1), 400 kHz | `&i2c1` = same controller, 400 kHz (unchanged) |
| LSM6DS3 | `lsm6ds3-new` MTK drivers, addr forced 0x6B | `st_lsm6dsx` (`st,lsm6ds3`) `imu@6b` |
| BMI160 | `bmi160_acc`/`bmi160_gyro` MTK drivers, addr forced 0x69 | `bmi160` (`bosch,bmi160`) `imu@69` |
| ALS/PS | `stk3x1x-new`, 0x48 | `stk3310` (`sensortek,stk3311`) `light-sensor@48` |
| IMU interrupt | none (HAL polling) | none (raw sysfs reads; iio-sensor-proxy polls) |
| ALS/PS interrupt | EINT11 level-low, PS interrupt, ALS polled | EINT11 (`<&pio 11 IRQ_TYPE_EDGE_FALLING>`), PS threshold events; ALS read on demand |
| ALS/PS pins | GPIO88 EINT11, pull-up | same pinmux (0x5801), pull-up |
| Orientation | `direction` 6 / 7 | `mount-matrix` = the same transform |
| STK PID check | high nibble 0x1/0x2/0x3 | same (delta) |
| STK control regs | PSCTRL 0x31, ALSCTRL 0x39, LEDCTRL 0xFF (SA: 0x3F), WAIT 0x07 | same values written at init (delta) |
| PS threshold | high 50 / low 40 | `proximity-near-level = <50>` (exported as `near_level`); thresholds settable via IIO events |
| ALS lux table | `als_level`/`als_value` 15/16-step table in DT | none; raw count × `in_illuminance_scale` |
| Magnetometer | MMC3530KJ @0x30 node, no driver built | not described |
| Step counter / significant motion | `MTK_BMI160_STC`, sensor-hub-style virtual sensors in the MTK HAL | not available (no mainline equivalent) |

Mount matrices (IIO: corrected = M · raw, rows = device x, y, z):

```
imu@6b (LSM6DS3, direction 6):   1  0  0 /  0 -1  0 /  0  0 -1
imu@69 (BMI160,  direction 7):   0 -1  0 / -1  0  0 /  0  0 -1
```

### Reasons for the differences

- **One node per chip, at the forced address.** The MTK split into separate
  acc/gyro I2C clients is a HAL artefact; both mainline drivers expose acc
  and gyro from one device. Putting nodes at the stock DT addresses
  (0x68/0x6A) would talk to the wrong address because the stock drivers never
  used them.
- **Edge-falling instead of level-low on EINT11.** `stk3310` requests its IRQ
  with `IRQF_TRIGGER_FALLING`, which overrides the DT trigger type; the DT states what the driver actually uses.
  The pin, pull and polarity are the stock ones.
- **No IMU interrupt.** Stock does not use one (GPIO65 is muxed as GPIO with
  pull-down). The BMI160 INT pin wiring (INT1 vs INT2) is not known from any
  source, and `st_lsm6dsx` would need the drdy pin routing too, so polling is
  both the stock behaviour and the safe choice.
- **`stk3310.c` delta.** Mainline 6.6 rejects every PID except 0x13, 0x1D,
  0x12, 0x51, so an STK3310SA (0x17) or STK3311SA (0x1E) would not bind; the
  stock driver accepts the whole family. The delta applies the stock rule and
  writes the stock control registers so ALS/PS gain and LED drive match
  Android (mainline only relies on power-on defaults). Later mainline also
  relaxed this check (unknown IDs only warn).
- **No lux table.** The stock table is the MTK HAL's level mapping for
  Android's auto-brightness, not a calibration of the chip; userspace
  (iio-sensor-proxy / KWin) does its own mapping from the IIO value.

## Build artefacts

`nix build .#packages.aarch64-linux.bootimg` on `gemini-sensors`. Copies in
`C:\gemini-install\` (see the report for the exact names and SHA256):

- `boot-sensors.img` — `mt6797-a53-sb` + this branch;
- `sensors-modules\` — the IIO module tree of this kernel
  (`kernel/drivers/iio/...`, same layout as
  `/lib/modules/6.6.157/kernel/drivers/iio`); new are
  `imu/st_lsm6dsx/st_lsm6dsx{,_i2c,_spi}.ko`, `imu/bmi160/bmi160_{core,i2c}.ko`
  and `light/stk3310.ko`, the rest equals what the phone has.

## Test plan (on the device, with the user)

Nothing here has run on hardware yet. Steps 1–2 need root.

1. **Install modules and flash.** Copy the three new driver directories
   (nothing existing is overwritten), then flash the boot image:
   ```
   M=/lib/modules/6.6.157/kernel/drivers/iio
   sudo mkdir -p $M/imu
   sudo cp -r sensors-modules/kernel/drivers/iio/imu/bmi160 sensors-modules/kernel/drivers/iio/imu/st_lsm6dsx $M/imu/
   sudo cp sensors-modules/kernel/drivers/iio/light/stk3310.ko $M/light/
   sudo depmod -a
   ```
   Flash `boot-sensors.img` to `boot` the usual way, reboot.
2. **Probe result.**
   ```
   dmesg | grep -iE 'stk3310|bmi160|lsm6dsx|i2c i2c-1'
   ls /sys/bus/i2c/devices/ | grep '^1-00'
   for d in /sys/bus/iio/devices/iio:device*; do echo "$d $(cat $d/name)"; done
   ```
   Expected: `1-0048` bound to `stk3310` ("chip id 0x..": note the value),
   and exactly one of `1-0069` (bmi160) / `1-006b` (st_lsm6dsx) bound; the
   other logs an ID mismatch / `-ENXIO` and stays unbound. If **neither** IMU
   binds, record the dmesg lines (the chip may be at another address).
   If the modules do not autoload: `sudo modprobe stk3310 bmi160_i2c st_lsm6dsx_i2c`.
3. **Raw values (no root).** For the IMU device:
   ```
   cd /sys/bus/iio/devices/iio:deviceN
   cat name in_accel_mount_matrix in_accel_scale
   for a in x y z; do echo $a $(cat in_accel_${a}_raw); done
   ```
   Lid open, PDA lying flat on the table, keyboard up: raw × scale on the
   corrected z axis should be about ±9.8 m/s² (apply the mount matrix to the
   raw x/y/z; Android convention gives +9.8 on z with the screen facing up).
   Note the sign of x/y when tilting each edge up, for step 4.
   Gyro: `in_anglvel_{x,y,z}_raw` near 0 at rest, changing when rotated.
4. **Orientation.** `sudo apt install iio-sensor-proxy` (Debian), then
   `monitor-sensor`: hold the device in landscape (normal, keyboard towards
   you) → `normal`; rotate 90° each way → `left-up` / `right-up`; upside down →
   `bottom-up`. If the reported orientation is consistently off by 90° or
   mirrored, the stock `direction` frame differs from the DRM
   panel-orientation frame; fix the `mount-matrix` (not the driver) and note
   the measured mapping here.
5. **ALS/PS.** On the `stk3310` device:
   ```
   cat in_illuminance_raw in_proximity_raw near_level
   grep -i stk /proc/interrupts
   ```
   Cover the ALS/PS window next to the screen with a finger: `in_proximity_raw` rises;
   shine a light: `in_illuminance_raw` rises. With iio-sensor-proxy:
   `monitor-sensor` prints "Light changed" / "Proximity value changed".
   The EINT11 count in `/proc/interrupts` grows only when PS threshold
   events are enabled (`events/in_proximity_thresh_either_en`).
6. **Suspend.** Close/open the lid a few times (suspend/resume) and repeat 3
   and 5; `stk3310` puts the chip in standby on suspend.
7. **Revert.** Reflash the previous boot image (`boot-a53-sb.img`); the
   extra modules can stay (nothing binds them without the DT nodes) or be
   removed: `sudo rm -r $M/imu/bmi160 $M/imu/st_lsm6dsx $M/light/stk3310.ko && sudo depmod -a`.

After step 2 identifies the chip, record it at the top of this file and
optionally disable the absent IMU node.
