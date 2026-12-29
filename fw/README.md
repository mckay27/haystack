# Haystack firmware

ESP-IDF firmware for the Haystack climate sensor: an ESP32-H2 Zigbee **sleepy end device**
that reports temperature, humidity and battery to Home Assistant (ZHA) and takes firmware
updates over Zigbee.

| | |
|---|---|
| Framework | ESP-IDF v5.5 (esp-zigbee-lib 2.1.0 targets v5.5.6), `idf.py` |
| Zigbee stack | [`espressif/esp-zigbee-lib`](https://components.espressif.com/components/espressif/esp-zigbee-lib) 2.1.x (`ezb_*` API) |
| Target | ESP32-H2-MINI-1U-H4S (4 MB flash) |
| Status | Builds cleanly for all three boards on ESP-IDF v5.5.6; **runs on rev 1**, not yet tried on `rev1-mod` or `rev2` hardware |

## Layout

```
fw/
├── CMakeLists.txt            project; version.txt -> PROJECT_VER and OTA file version
├── version.txt               firmware version (MAJOR.MINOR.PATCH)
├── partitions.csv            nvs, otadata, ota_0/ota_1 (1.75 MB each), zb_fct
├── sdkconfig.defaults        target, Zigbee ZED, light sleep, 32 kHz crystal, rollback
├── sdkconfig.mbedtls_minimal size trims from the esp-zigbee-sdk examples
├── haystack-fw.code-workspace
├── main/
│   ├── app_main.c            boot: NVS, power management, module start-up
│   ├── board.h               pin maps: rev1, rev1-mod, rev2
│   ├── zb_device.c           endpoint/clusters, commissioning, reporting
│   ├── sensors.c             measurement loop, battery cutoff
│   ├── ota.c                 Zigbee OTA client -> esp_ota slots
│   ├── ota_file_parser.[ch]  vendored from esp-zigbee-sdk examples
│   ├── button.c              SW2: pair / report now / factory reset
│   ├── status_led.c          RGB LED (common anode)
│   └── Kconfig.projbuild     "Haystack" menu: identity, timing, battery
├── boards/                   per-board sdkconfig presets (HAYSTACK_BOARD=...)
├── components/
│   ├── sht4x/                SHT41 single-shot driver
│   └── max17048/             fuel gauge driver
└── tools/
    ├── idf.sh                runs idf.py with ESP-IDF's environment (works from fish)
    └── make_ota.py           wraps the app .bin as a Zigbee OTA file + index.json
```

## Setup

Install ESP-IDF **v5.5.6** for the ESP32-H2 (once) with the
[ESP-IDF Installation Manager](https://github.com/espressif/idf-im-ui) (EIM), GUI or CLI.
Include the CMake and Ninja tools, so the build doesn't depend on the system's versions:

```bash
eim install -i v5.5.6 -t esp32h2
```

Don't use ESP-IDF 6.x: esp-zigbee-lib 2.1 is built for 5.5, and `idf_component.yml` rejects 6.x.

`tools/idf.sh` finds ESP-IDF, in order: an already activated shell (`eim shell`), `$IDF_PATH`,
the version selected in EIM (`~/.espressif/tools/eim_idf.json`), then `~/esp/esp-idf`. In VS
Code, open `fw/haystack-fw.code-workspace`, install the recommended ESP-IDF extension, and pick
v5.5.6 with "ESP-IDF: Select Current ESP-IDF Version".

## Build and flash

The first build downloads `esp-zigbee-lib` into `managed_components/` and writes
`dependencies.lock`. Commit the lock file.

```bash
tools/idf.sh build
```

```bash
tools/idf.sh flash monitor
```

The USB-C port is the console (USB Serial/JTAG, usually `/dev/ttyACM0`). While a USB host is
connected the chip doesn't auto light-sleep, so logs and flashing keep working. After every
boot it also stays awake for 10 s (`CONFIG_HAYSTACK_BOOT_AWAKE_S`), so the host has time to
connect: the port stops working once the chip has light-slept. If the chip
won't enter the bootloader, hold GPIO9 low and press SW3 (reset): on rev 2 and reworked rev 1
that's SW2, on rev 1 short TP1 to GND.

For bringup, `HAYSTACK_BOARD=rev1-bench` builds rev 1 with light sleep off
(`CONFIG_HAYSTACK_BENCH_NO_LIGHT_SLEEP`), so the console stays up. Don't use it on battery, for
sleep-current measurements or for OTA images: it has the same OTA image type as `rev1`.

Firmware settings live under **Haystack** in `tools/idf.sh menuconfig`.

### Board revision

| Board | Choose for | SW2 | VBUS sense | Peripheral domain in light sleep | OTA image type |
|---|---|---|---|---|---|
| `rev1` (default) | rev 1 as built | GPIO2 | none | stays on | 0x4810 |
| `rev1-mod` | rev 1 after the rev 2 rework | GPIO9 | GPIO2 | powered down | 0x4811 |
| `rev2` | rev 2 | GPIO9 | GPIO1 | powered down | 0x4820 |

Pick the board under **Haystack > Board revision** in menuconfig, or build a board in its own
directory (`build-<board>/`, with its own `sdkconfig` there):

```bash
HAYSTACK_BOARD=rev1-mod tools/idf.sh build flash monitor
```

The board sets the pin map, whether the peripheral power domain powers down in light sleep,
and the OTA image type. Each board has its own image type, so ZHA never offers one board's
firmware to another. Switching an existing `sdkconfig` from rev1-mod or rev2 back to rev1
fails the build until you turn off `CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP`, because
SW2 on GPIO2 couldn't wake the chip.

## Behaviour

| Event | What happens | LED |
|---|---|---|
| First boot (factory new) | Searches for a network, up to 10 attempts with backoff | 2× blue, then 3× green on join |
| SW2 short press, not joined | Starts pairing again | 2× blue |
| SW2 short press, joined | Measures and reports immediately | 1× green |
| SW2 held 5 s | Factory reset: leaves the network, erases Zigbee state, reboots | red |
| Removed in Home Assistant | Reboots factory new and searches again | 3× red |
| Every 60 s (`CONFIG_HAYSTACK_MEASURE_INTERVAL_S`) | SHT41 + MAX17048 read and the attributes updated (see reporting below) | — |
| Identify in Home Assistant | Flashes for the requested time (Identify), or plays the requested effect | white, twice a second |
| Parent router lost, or can't rejoin after a reboot | Rejoins with backoff: 5 s, 10 s, 20 s … every 15 min at most | — |
| 60 s after joining, then daily | OTA Query Next Image to ZHA | cyan when a download starts |
| Cell below 3.1 V, not on USB power | Deep sleep with no wake source, until reset | 5× red |

**Reporting.** Until ZHA configures reporting for an attribute, the firmware reports it to the
coordinator itself after every measurement. Once ZHA has configured it (during the interview),
the stack reports it using ZHA's intervals and change thresholds, and the firmware stays out of
the way. A button press and a fresh join always report everything.

Temperature is the exception: ZHA only asks for changes of 0.5 °C, so the firmware also sends it
whenever it has moved 0.1 °C since its last report (`CONFIG_HAYSTACK_TEMP_REPORT_DELTA`, in
0.01 °C; 0 turns this off). ZHA's own reports continue, so now and then a value is sent twice.

Pair it like any Zigbee device: in Home Assistant, **Settings → Devices → Add device (Zigbee)**,
then power the board or press SW2.

### Zigbee data model (endpoint 1, HA profile, device 0x0302)

| Cluster | Role | Attributes used |
|---|---|---|
| Basic 0x0000 | server | ManufacturerName `Haystack`, ModelIdentifier `haystack-climate`, SWBuildID, PowerSource = battery |
| Identify 0x0003 | server | |
| Power Configuration 0x0001 | server | BatteryVoltage (100 mV), BatteryPercentageRemaining (0.5 %), BatterySize/Quantity/RatedVoltage |
| Temperature Measurement 0x0402 | server | MeasuredValue (0.01 °C) |
| Relative Humidity 0x0405 | server | MeasuredValue (0.01 %) |
| Poll Control 0x0020 | server | LongPollInterval / ShortPollInterval match the idle and fast poll intervals; 1 h check-in |
| OTA Upgrade 0x0019 | client | manufacturer 0x131B, image type per board (see above) |

All of these are standard clusters, so ZHA creates the entities without a quirk.

## OTA updates

1. Bump `version.txt`. The OTA file version is `MAJOR<<24 | MINOR<<16 | PATCH<<8`, and ZHA only
   offers an image newer than the running one.
2. Build and package each board, adding them all to one index:
   ```bash
   HAYSTACK_BOARD=rev1-mod tools/idf.sh build
   ```
   ```bash
   python3 tools/make_ota.py --build-dir build-rev1-mod --index dist/index.json --url-base https://github.com/mckay27/haystack/releases/download/fw-v0.1.0
   ```
   This writes `build-<board>/haystack-<board>-<ver>.ota` and adds it to `dist/index.json`
   (Zigbee2MQTT format), replacing any older entry for that board.
3. Publish them. Tagging `fw-vX.Y.Z` (matching `version.txt`) makes CI build every board and
   publish a release with the `.ota` files and a merged `index.json` (see [CI](#ci)). Then add
   the provider to ZHA once, in `configuration.yaml`:
   ```yaml
   zha:
     zigpy_config:
       ota:
         extra_providers:
           - type: z2m
             url: https://github.com/mckay27/haystack/releases/latest/download/index.json
   ```
   To test an image before releasing it, copy `index.json` and the `.ota` files into one folder
   on the Home Assistant host and use the local provider instead, which loads each entry's
   `path` (the file name) from beside the index:
   ```yaml
           - type: z2m_local
             index_file: /config/zigpy_ota/index.json
   ```
4. The update appears in Home Assistant under **Settings → Updates** once the device next
   queries (within a day, or right after it rejoins). Press SW2 first to wake it up quickly.
5. **Expect it to take one to two hours.** zigpy sends at most 50 bytes per block, so a ~560 KB
   image is about 11,500 blocks. The device polls fast for the whole download; leave it near
   its parent, and on a charged cell or USB.

A new image marks itself valid only after it rejoins the network. If it can't, the
bootloader returns to the previous slot on the next reset.

## CI

- `.github/workflows/fw-build.yml` builds every board in the `espressif/idf:v5.5.6` container on
  each push or pull request that touches `fw/`. It fails on compiler warnings in `main/` or
  `components/`, and uploads each board's `.ota` file and full flash image as artifacts.
- `.github/workflows/fw-release.yml` runs on a `fw-vX.Y.Z` tag, which must match `version.txt`.
  It builds every board and publishes a release with the `.ota` files, a merged `index.json`
  and the full flash images, marked as the latest release so the ZHA provider URL in
  [OTA updates](#ota-updates) always finds the newest `index.json`.

## Known limitations

- **Partly tested on hardware.** On rev 1, joining ZHA and the temperature, humidity and battery
  readings in Home Assistant work. Sleep current, the battery cutoff, range and OTA are untested,
  and `rev1-mod` and `rev2` haven't run on hardware. All three build without warnings on ESP-IDF v5.5.6
  (`sdkconfig.mbedtls_minimal` produces 12 expected "unknown kconfig symbol" warnings for its
  ESP-IDF 6 section).
- **I2C bus stuck once.** During rev 1 bringup both I2C devices stopped responding once (`clear bus
  failed`). It recovered, but the cause wasn't found.
- **Rev 1 wake pins.** On the ESP32-H2 only GPIO7–14 can wake the chip from light sleep with the
  peripheral power domain off, or from deep sleep. On rev 1, SW2 (GPIO2) is outside that range,
  so the `rev1` build keeps the peripheral domain powered in light sleep, which costs sleep
  current. `rev1-mod` and `rev2` move SW2 to GPIO9 and power the domain down.
- **Peripheral power-down is untested.** On `rev1-mod` and `rev2`, SW2 wakes the chip through
  EXT1, and the I2C bus is created with `allow_pd`. Check on hardware that SW2 still triggers
  its interrupt after the first light sleep, that I2C reads still work after waking, and the
  sleep current.
- **Fast polling** (for 120 s after joining, 60 s after a SW2 press, and during an OTA download)
  uses `ezb_nwk_set_keepalive_interval()`. Check on hardware that this really shortens the
  data-poll period in 2.x, and that the Poll Control server doesn't override it after a
  check-in (`zb_device.c`, `TODO(hw)`).
- **Battery entity in ZHA.** ZHA only creates the battery entity if the node descriptor says
  the device isn't mains-powered. Rev 1 does this correctly. The log shows the flags on joining
  ("Node descriptor: ..."); after a firmware change to them, use Reconfigure in ZHA.
- **Check on hardware:** that Identify arrives as a write of IdentifyTime (the library's docs
  only say it is delivered through the core action handler), that rejoining through BDB
  initialization works after the parent is lost, and that ZHA's reporting configuration shows
  up through `ezb_zcl_reporting_info_find()`.
- **No VBUS sense on rev 1.** The `rev1` build skips the battery cutoff whenever a USB host is
  attached, because it can't otherwise tell it is running from USB; a USB wall charger isn't
  detected. `rev1-mod` and `rev2` read VBUS directly. Neither reports the power source to ZHA yet.
- The MAX17048 ALERT line (GPIO3, on every board) isn't used; the state of charge is polled on each
  measurement, and the alert is cleared each time.
