# AC-esp32

An ESP32 board that runs a portable De'Longhi air conditioner over **infrared**, with a
temperature sensor next to the bed acting as the real thermostat. It's built with
[ESPHome](https://esphome.io), plus a small custom C++ component that adds a
remote-control web page.

On this AC unit, changing the setpoint doesn't actually change the air temperature.
So the controller manages the room by **switching the AC on and off** (and pausing in
fan mode), never by changing the setpoint.

## Hardware

| Part | Connection | Notes |
|---|---|---|
| ESP32 WROOM-32 dev board (ESP32-D0WD-V3, CP2102 USB-UART) | USB | chip rev 3.1, 4 MB flash; `variant: esp32` (`board: esp32dev`) |
| IR LED KY-005 + PN2222 NPN driver | `GPIO25` | sends NEC codes to the AC (address `0xFF1F`); see wiring below |
| Temperature sensor | DHT11 on `GPIO4` | **being replaced by an SHTC3** on I2C (see Roadmap) |
| SSD1306 0.96" 128x64 OLED (yellow/blue) | I2C: SDA `GPIO21`, SCL `GPIO22` | address `0x3C`; shows target, actual temperature and state |
| IR receiver KY-022 (optional) | `GPIO23` | only needed to capture new IR codes; disabled in the config |

The AC is a portable **De'Longhi EX93**.

### Wiring

```
IR transmitter (a transistor gives the LED more current, so more range than a GPIO alone):

   5V ── 10 Ω ── IR LED (anode → cathode) ── C ┐
                                               PN2222 (NPN)
   GPIO25 ── 1 kΩ ─────────────────────────── B ┤
                                               E ┘── GND

I2C bus (shared):            DHT11 (until replaced):
   3V3    ── OLED VCC           3V3    ── VCC
   GND    ── OLED GND           GND    ── GND
   GPIO21 ── OLED SDA           GPIO4  ── DATA
   GPIO22 ── OLED SCL
```

**Power:** use 5 V from USB. A 9 V PP3 battery caused brownouts (resets); a 6×AA
battery holder works.

### ESPHome notes

- **SSD1306 vs SH1106:** the kit's 0.96" yellow/blue OLED is an **SSD1306**: use
  `model: "SSD1306 128x64"` with no `offset_x`. With the SH1106 driver, the image
  shows a garbage strip on the left and broken text. Only real 1.3" SH1106 modules
  (132 columns) need the SH1106 driver and `offset_x: 2`.
- **web_server v3 groups:** set `sorting_group_id` and `sorting_weight` inside a
  nested `web_server:` block on each entity. The flat `web_server_sorting_weight:`
  key is invalid.
- **Selects:** read them with `.current_option()`. `.state` was removed in 2026.7.0.
- **`remote_receiver`:** use `buffer_size: 2kb`; `memory_blocks` is invalid on this chip.
- **An unconnected `remote_receiver` pin picks up noise** and floods the log with
  "Buffer overflow" warnings, so keep that block commented out when the receiver isn't
  connected.

## Files

| File | Purpose |
|---|---|
| `dhc11_state_machine.yml` | **The current config**: install this one |
| `components/ac_page/` | Custom C++ component: the AC remote web page on port 8080 |
| `secrets.yaml` | Wi-Fi, passwords, API key. **Not in git**; you create it yourself (see below) |

## How it works

The ESP32 can't see what the AC is doing. Instead, it keeps a **belief** about the AC
(on or off, and which mode: cold, dry or fan) and updates it after each IR command it
sends. A control loop runs every minute:

- **AC off, room at or above the target temperature:** turn the AC on in COLD mode.
  - **Predictive turn-on** (optional): fit a line through the last N temperature
    readings, and switch on early if the room is about to reach the target.
- **AC on, room above target + gap:** keep cooling, or go back from FAN to COLD.
- **AC on, room at or below the target:**
  1. after the *"Fan on after"* delay, switch to **FAN** mode (a pause);
  2. after the *"Turn off after"* timeout in FAN, **power off**.
- **Between the target and target + gap:** do nothing. This prevents rapid
  on/off switching.
- **AC protection timeout:** the minimum time the AC stays off before it may restart.
- **Schedule:** an optional time window (on and off hour and minute) for automatic
  control, using SNTP time (`Europe/Madrid`).

### Required initial state (set once with the physical remote)

AC **on**, **COLD** mode, **27 °C** on the AC itself, fan **AUTO** in COLD mode and
**1** in FAN mode. The AC remembers the fan speed separately for each mode.

If someone changes the mode with the physical remote, the belief becomes wrong. Fix it
with **Resync -> AC is ON, COLD** or **Resync -> AC is OFF** in the web interface.

### IR codes (NEC, address 0xFF1F)

| Button | Code | | Button | Code |
|---|---|---|---|---|
| Power | `0x7C83` | | Mode | `0x3EC1` |
| Temp up | `0x7B84` | | Fan | `0x3FC0` |
| Temp down | `0x7F80` | | Eco | `0x7D82` |
| Night | `0x7986` | | | |

The mode button cycles: cold → dry → fan → cold.

## Setup

### 1. ESPHome

Use the **ESPHome Device Builder** app (macOS), or the command-line tool. The app keeps
its own copy of the tool here:

```bash
"$HOME/Library/Application Support/io.esphome.builder/python/bin/esphome" version
```

To call it simply as `esphome`, add this line to `~/.bash_profile`:

```bash
alias esphome="$HOME/Library/Application\ Support/io.esphome.builder/python/bin/esphome"
```

### 2. `secrets.yaml`

Create `secrets.yaml` next to the config. It's ignored by git, so never commit it.

```yaml
wifi_ssid: "your-2.4GHz-network"
wifi_password: "..."
esp32_elegoo_startkit__ap_ssid: "AC fallback hotspot"
esp32_elegoo_startkit__ap_password: "..."          # at least 8 characters
esp32_elegoo_startkit__encryption_key: "..."       # openssl rand -base64 32
esp32_elegoo_startkit__web_username: "..."         # login for the port 8443 page
esp32_elegoo_startkit__web_password: "..."
ac_page_user: "..."                                # login for the port 8080 page
ac_page_pass: "..."
```

### 3. Build and install

Over USB. On first connection, macOS asks *"Allow accessory to connect?"*; click **Allow**.

```bash
esphome run dhc11_state_machine.yml --device /dev/cu.usbserial-0001
```

Over Wi-Fi (OTA), once the board is on your network:

```bash
esphome run dhc11_state_machine.yml --device esp32-elegoo-startkit.local
```

## Using the board

The board serves **two web pages**. Open them from any device on the same Wi-Fi
network.

| Page | URL | What for |
|---|---|---|
| **AC remote** (custom) | `http://esp32-elegoo-startkit.local:8080` | Day-to-day use: IR buttons, current temperature, AC state, auto settings |
| **ESPHome web UI** | `http://esp32-elegoo-startkit.local:8443` | All sensors and controls, grouped: Info, Manual control, Auto settings, Prediction, Time schedule. Also the **live log**. |

Both pages ask for the login from `secrets.yaml`.

If `.local` doesn't resolve, look up the board's IP address on your router, or in the
log line `wifi: Connected` / `IP Address: ...`, and use `http://<ip>:8080`.

If the board can't join Wi-Fi, it starts its own hotspot
(`esp32_elegoo_startkit__ap_ssid`). Connect to it, and a page opens where you can
choose another network.

### Checking which firmware is running

The firmware reports its build time at startup:

```
ESPHome version 2026.7.4 compiled on 2026-12-06 20:08:53 +0100
```

You can see this line in three places:

- **Web UI** (port 8443): the log panel at the bottom of the page.
- **Logs over Wi-Fi or USB:**
  ```bash
  esphome logs dhc11_state_machine.yml
  ```
  ```bash
  esphome logs dhc11_state_machine.yml --device /dev/cu.usbserial-0001
  ```
- **The local build:** the last build time is printed at the end of `esphome compile`
  (`build_time_str=...`).

If the board's time matches the local build, the board runs exactly what's in this
repository.

## Roadmap

- [ ] Replace the DHT11 with an **SHTC3** (I2C, same bus as the OLED, no new pins)
