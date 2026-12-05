# R2 Clock

An e-paper clock for the **Elecrow CrowPanel ESP32-S3 2.13" E-Paper HMI** (250×122, black/white).
Everything runs over USB: no WiFi, no Bluetooth.

- The clock asks the computer for the time over USB serial when it boots.
- Between syncs it keeps time on the ESP32's own crystal (typically within a second or two per day).
- Every 10 minutes (adjustable) it asks again and corrects itself. The host logs how far it drifted.
- The UTC offset comes from the computer on every sync, so daylight-saving changes are picked up automatically.
- Unplugged from the computer (on battery or a phone charger), the clock keeps running. The footer then shows `no sync 3h` until it can sync again.

```
firmware/R2Clock/   Arduino sketch for the board
host/               r2clock_sync.py: the computer side (macOS / Linux / Windows)
```

## 1. Flash the firmware

Arduino IDE (or `arduino-cli`):

1. Install the **esp32 by Espressif** board package (Elecrow tested with 2.0.x; 3.x should also work).
2. Install the **Adafruit GFX Library** from the Library Manager. It pulls in Adafruit BusIO.
3. Board settings:
   - Board: **ESP32S3 Dev Module**
   - USB CDC On Boot: **Disabled**. The USB port is a CH340 serial chip wired to UART0. If this is enabled, the serial output goes to the wrong place.
   - Flash Size: 8MB. PSRAM: optional, not used.
4. Open `firmware/R2Clock/R2Clock.ino` and upload.

With `arduino-cli`:
```sh
arduino-cli core install esp32:esp32
arduino-cli lib install "Adafruit GFX Library"
arduino-cli compile --upload -p /dev/cu.wchusbserial210 \
  --fqbn esp32:esp32:esp32s3:CDCOnBoot=default,FlashSize=8M firmware/R2Clock
```

## 2. Run the sync companion

```sh
pip install pyserial psutil
python3 host/r2clock_sync.py            # auto-detects the CH340 port
python3 host/r2clock_sync.py --24h      # 24-hour display (default is 12-hour)
python3 host/r2clock_sync.py --list     # show serial ports
```

Close the Arduino Serial Monitor first: only one program can have the port open at a time.

### Start it automatically on macOS

```sh
host/macos/install_agent.sh          # add --24h etc. if you like
host/macos/install_agent.sh --uninstall
```
Log: `~/Library/Logs/r2clock_sync.log`

### Start it automatically on Windows

Install Python 3.7+ from python.org (the Microsoft Store build can't run at boot). If the board doesn't show up as a COM port, install the CH340 driver. Then double-click `host\windows\install_task.cmd`, or from PowerShell:

```powershell
host\windows\install_task.cmd                 # start at boot (one UAC prompt)
host\windows\install_task.cmd --24h           # extra args go to r2clock_sync.py
host\windows\install_task.cmd -Mode Logon     # start when you log in instead
host\windows\install_task.cmd -Uninstall
```

This builds a private Python environment in `host\.venv` (pyserial + psutil). It then registers the Task Scheduler task **R2Clock Sync**, which runs the script with `pythonw.exe`, so no window appears.

- **Startup mode** (default) runs as SYSTEM when Windows boots, before anyone logs in. Log: `C:\ProgramData\R2Clock
2clock_sync.log`
- **Logon mode** runs as you after you log in. Log: `%LOCALAPPDATA%\R2Clock
2clock_sync.log`. Use this if you want the dial's volume keys: a SYSTEM task can't send them to your desktop.

Re-run the installer after moving the repo folder. Manage the task in Task Scheduler, or with `Start-ScheduledTask "R2Clock Sync"` / `Stop-ScheduledTask "R2Clock Sync"`. Stop it before flashing firmware or opening the Serial Monitor, because it holds the COM port.

To run it by hand: `host\.venv\Scripts\python.exe host
2clock_sync.py` (or `--port COM5`).

### Linux

Add yourself to the serial group (`sudo usermod -aG dialout $USER`, or `uucp` on Arch), then log out and back in. Use a systemd user service or cron `@reboot` to run it at login.

## Configuration (`firmware/R2Clock/config.h`)

| Setting | Default | Meaning |
|---|---|---|
| `EPD_CHIP_SELECT` | `EPD_CHIP_AUTO` | Elecrow ships two display controllers (SSD1680 or JD79661). The firmware detects which one from the BUSY pin, and prints `chip=` on the serial port at boot. Force one here if detection gets it wrong. |
| `FLIP_180` | 0 | Rotate the picture if it comes out upside down. |
| `FULL_REFRESH_EVERY` | 30 | SSD1680: partial refreshes (no flash) every minute, with a full refresh every N updates to clear ghosting. |
| `JD79661_EXPERIMENTAL_PARTIAL` | 0 | JD79661: Elecrow's own examples only use full refreshes, so this board flashes once a minute by default. Set it to 1 to try the faster partial waveform. |

## Screens and buttons

- **MENU / EXIT** cycle the screens: **clock → system → top processes**.
  - *System:* CPU and GPU usage with temperatures, RAM usage, network down/up.
  - *Top processes:* the 3 busiest apps by CPU (same-name processes added together; 100% = one core), with memory.
- **Side dial** controls the computer's volume: up/down (hold to repeat), press = mute. Turn this off with `--no-volume`.

Temperature sources: Apple Silicon Macs via IOKit sensors (no sudo); Linux via `psutil`; NVIDIA GPUs via `nvidia-smi`. Windows CPU temperature needs [LibreHardwareMonitor](https://github.com/LibreHardwareMonitor/LibreHardwareMonitor/releases) running with **Options → Remote Web Server → Run** (and *Run On Windows Startup*). The sync script reads `http://localhost:8085/data.json`; without it, CPU temperature shows `--`. Info screens need `pip install psutil`.

## Serial protocol

115200 baud, one command per line:

| Direction | Line |
|---|---|
| clock → host | `R2CLOCK HELLO <ver> chip=<name>` |
| clock → host | `R2CLOCK SYNC <millis>` (time request) |
| host → clock | `T <epoch_ms> <utc_offset_s> <echo_millis> <12\|24> <interval_s>` |
| clock → host | `R2CLOCK OK adj_ms=<correction> since_s=<seconds since last sync>` |
| host → clock | `N <computer name>` (every 5 s; shown in the footer, doubles as a heartbeat) |
| host → clock | `O <mac\|windows\|linux>` (with `N`; shows an Apple or Windows logo beside the time) |
| host → clock | `PING` → `R2CLOCK PONG`, `FULL` → full refresh |

The clock adds half the request/reply round trip (`now - echo_millis`) to the received time, so serial latency doesn't make it run slow.
