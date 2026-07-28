# Desk Gremlin

An ESP32 desk display that polls a PC over HTTP and rotates through graphical system vitals, Pi agent activity, ChatGPT Codex usage, weather, clock, and calendar data on a 0.96-inch SSD1306 OLED.

## Hardware

- Generic ESP32 DevKit V1
- 128x64 SSD1306 I2C OLED at address `0x3C`
- OLED SDA to GPIO 21
- OLED SCL to GPIO 22
- OLED VCC to 3.3V
- OLED GND to GND

## Configure and flash

1. Edit `include/config.h` and set `WIFI_SSID` and `WIFI_PASSWORD`.
2. Confirm `STATS_URL`. This PC currently uses `192.168.100.245`.
3. Build and upload:

   ```sh
   uvx --with pip platformio run --target upload
   ```

4. Optional serial diagnostics:

   ```sh
   uvx --with pip platformio device monitor
   ```

The firmware shows setup instructions on the OLED when the SSID is blank.

## PC stats server

PC-side settings are in `pc_config.py`. Zagreb weather is configured by default. To enable calendar events, set `ICS_URL` to your private iCalendar subscription URL. The file is ignored by git because calendar URLs often contain credentials.

Pi agent status is read from heartbeat files written by the bundled extension. Install it globally so every Pi session is visible:

```sh
mkdir -p ~/.pi/agent/extensions
ln -sf "$PWD/pi-extension/desk-gremlin-status.ts" \
  ~/.pi/agent/extensions/desk-gremlin-status.ts
```

Run `/reload` in existing Pi sessions after installing it. The extension records only session metadata, including project name, state, active tool, model, and reasoning level. It does not record prompts or tool arguments. Heartbeats are stored in `~/.cache/pi-agent-status/`; the server ignores stopped sessions and heartbeats older than 30 seconds.

ChatGPT Codex limits are queried every five minutes from the account in `~/.pi/agent/auth.json`. Set `PI_AUTH_PATH` for a different credential file. The access token stays on the PC and is never included in `/stats`. Time windows are labeled from their actual duration, and usage-based plans without metered windows are supported.

Run the server in the foreground:

```sh
uv run pc_stats.py
```

Test it from the PC:

```sh
curl http://127.0.0.1:8765/stats
```

The bundled `desk-gremlin.service` can be installed as a systemd user service:

```sh
mkdir -p ~/.config/systemd/user
cp desk-gremlin.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now desk-gremlin.service
```

If a firewall is active, allow TCP port 8765 from the local network. The server has no authentication, so do not expose it to the internet.

## Display rotation

The display changes every five seconds between:

- System activity, with a CPU sparkline, RAM bar, temperature, and download/upload sparklines
- Active Pi agents and ChatGPT Codex limits represented as progress bars
- Local clock, Zagreb weather, and the next calendar event

The activity screen is skipped when no Pi agent is active and Codex usage cannot be queried. Stats refresh every three seconds. The ESP32 keeps the latest 60 system samples in RAM, providing about three minutes of graph history without writing to flash. History resets when the device restarts. If the PC or Wi-Fi disappears, the gremlin complains for one minute and then turns the OLED panel off until service returns.

To reduce OLED differential aging, the firmware uses reduced contrast and shifts rendered content by one pixel over a four-minute cycle. Persistent setup and offline screens automatically shut the panel down after one minute.
