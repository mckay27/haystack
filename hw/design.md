# Battery-Powered Climate Sensor

## Purpose

- Build a long-life, battery-powered temperature and humidity sensor for Home Assistant.
- Use an ESP32-H2 for Zigbee or Thread connectivity; protocol selection remains open.
- Keep design decisions and unresolved selections visible as the hardware develops.

## Proposed Architecture

- **Main board:** ESP32-H2, battery interface and monitoring, status LED, and USB-C.
- **Remote sensor board:** temperature/humidity sensor mounted away from heat-generating components.
- **Board connection:** sensor board breaks away from the main PCB at mousebites; reconnects through 4-pin FFC connectors.
- **Battery:** replaceable 18650 cell; no onboard USB charging.

## Hardware

| Function | Current direction | Status |
|---|---|---|
| Wireless MCU | ESP32-H2 | Proposed |
| Temperature/humidity | Sensirion SHT41 with SF2 filter cap | Selected |
| Battery fuel gauge | Analog Devices MAX17048 | Selected |
| Battery protection | DW01A with FS8205A dual N-channel MOSFET | Selected |
| 3.3 V regulation | TI TPS63900 buck-boost converter | Selected |
| USB/battery source selection | TI TPS2116 power mux; USB priority | Proposed |
| Battery system-power switch | JS102011SAQN controlling a TI TPS22917DBVR load switch | Proposed |
| Sensor-board FFC | Molex 200528-0040, 4-position, 1.0 mm pitch | Selected |
| Status | Simple, low-power status LED | Proposed |
| USB-C | GCT USB4730-GF-A-KIT (USB 2.0, IP67) | Selected |
| USB charging | Not included; replaceable cell | Excluded |

- MAX17048 is for a single-cell Li-ion 18650; keep it connected to the battery while the ESP32 sleeps and validate its state-of-charge estimate with the selected cell.
- Use DW01A/FS8205A for cell protection; verify the exact variants and cell voltage/current limits. Shut down before the protector's undervoltage trip.
- The remote sensor measures ambient temperature, which may differ from battery temperature for gauge compensation.
- Install the USB-C kit gasket as specified; seal and validate the enclosure interface. Confirm the -30°C connector temperature minimum suits the installation.

### Power path and operation

- **Battery:** 18650 → DW01A/FS8205A protection → protected battery rail.
- **Fuel gauge:** MAX17048 remains connected on the battery side of the system-power switch, so it stays powered when battery operation is switched off.
- **Battery system path:** protected battery rail → TPS22917DBVR load switch → TPS2116 VIN2.
- **USB system path:** USB-C VBUS → TPS2116 VIN1. Add USB-C sink Rd resistors on CC1/CC2; keep USB load within the source-advertised current.
- **Source selection:** TPS2116 gives USB priority when VBUS is present and falls back to the battery when it is absent. Its reverse-current blocking prevents the selected source from feeding the other.
- **Regulation:** TPS2116 output → TPS63900 buck-boost → regulated 3.3 V rail for the ESP32-H2, sensor board, and status LED. Set the converter input-current limit high enough for radio bursts.
- **Charging:** VBUS is not connected to the cell; no USB charging circuitry is included.

| Battery switch | USB | Operation |
|---|---|---|
| ON | Absent | Battery powers the 3.3 V rail through protection, load switch, mux, and converter. |
| ON | Present | USB powers the 3.3 V rail; the battery is not charged. |
| OFF | Absent | Battery is disconnected from the system-power path; 3.3 V is off, but the fuel gauge remains powered. |
| OFF | Present | USB still powers the 3.3 V rail for programming; the battery remains disconnected from the system-power path. |

- JS102011SAQN is SPDT ON-ON, not center-off. Use it as a low-current control: one position drives the TPS22917 enable from the protected battery rail; the other drives it low. Verify terminal orientation and do not route radio peak current through the slide switch.
- TPS22917DBVR is a 1 V–5.5 V, 2 A, 6-pin SOT-23 part with 0.5 µA typical enabled current. Its reverse-current blocking activates around 0.5 A; rely on the TPS2116 for source isolation at lower currents.
- KiCad default libraries include symbol `Power_Management:TPS22917DBV` and footprint `Package_TO_SOT_SMD:SOT-23-6`.
- The JS102011SAQN has no specified ingress-protection rating. Keep it inside the sealed enclosure; an external actuator opening would need its own sealing solution. Prefer magnetic actuation through the enclosure or an explicitly IP-rated panel switch if external access is required.

### Sensor-board connection

- Place the sensor on the detachable board to reduce temperature bias from the MCU and power circuitry.
- Use the SF2 cap for sensor protection; the PCB and enclosure interfaces must also be sealed as required by the intended ingress protection.
- Recommended FFC pin order, pin 1 to 4: 3V3, SDA, GND, SCL. Keep the cable short, run I2C at 100 kHz, and place the bus pull-ups on the main board.
- Mark pin 1 on both boards and verify cable orientation against the Molex connector footprint.
- Verify environmental protection and measurement response in the assembled enclosure.

## Firmware

- **Decided:** custom ESP-IDF firmware (`idf.py`, no PlatformIO) running a Zigbee sleepy end device on `esp-zigbee-lib` 2.x; see [`fw/`](../fw/README.md).
- **Home Assistant:** pairs with ZHA on the existing ZBT-2 coordinator; standard clusters (temperature, humidity, power configuration) need no quirk. Firmware updates go over Zigbee OTA through ZHA.
- **Wake pins:** only GPIO7–14 can wake the ESP32-H2 from deep sleep, or from light sleep with peripherals powered down. On rev 1, SW2 (GPIO2) and the MAX17048 ALERT (GPIO3) can't, so the firmware keeps the peripheral domain on in light sleep. Rev 2 moves SW2 to GPIO9 (doubles as BOOT) and adds VBUS sense on GPIO1; reworked rev 1 boards use GPIO2 for VBUS sense. The firmware has a board option for each (`rev1`, `rev1-mod`, `rev2`).
- Firmware choices must support the battery-life target, which is not yet defined.

## Open Decisions

- ~~Choose Zigbee or Thread~~: Zigbee, because Home Assistant already runs ZHA on a ZBT-2 and has no Thread border router.
- Set measurable battery-life, operating-environment, and enclosure-protection targets before final component selection.
