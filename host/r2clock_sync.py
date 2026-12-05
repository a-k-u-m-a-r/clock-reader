#!/usr/bin/env python3
"""R2 Clock USB time-sync companion.

Answers the clock's time requests over USB serial. Works on macOS, Linux and
Windows (needs pyserial: pip install pyserial).

    python3 r2clock_sync.py               # auto-detect the port, run forever
    python3 r2clock_sync.py --port COM5   # Windows
    python3 r2clock_sync.py --24h --interval 300
    python3 r2clock_sync.py --once        # sync once, then exit
    python3 r2clock_sync.py --list        # show serial ports

It also streams CPU / GPU / RAM / network usage and temperatures, plus the
top 3 processes, for the clock's info screens (needs psutil: pip install psutil;
turn off with --no-stats). The clock's side dial controls the system volume
(up/down, press = mute); turn that off with --no-volume.
"""
import argparse
import datetime as dt
import glob
import re
import shutil
import subprocess
import sys
import time

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    sys.exit("pyserial is missing: run  pip install pyserial")

BAUD = 115200
# USB-serial chips used on ESP32 boards. The CrowPanel uses a CH340 (0x1A86).
KNOWN_VIDS = {0x1A86: "CH340", 0x303A: "Espressif USB", 0x10C4: "CP210x", 0x0403: "FTDI"}


_log_file = None  # set by --log; needed under pythonw.exe, which has no console


def open_log(path, max_bytes=1_000_000):
    """Append to a log file, keeping one old copy once it passes max_bytes."""
    global _log_file
    import os
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    try:
        if os.path.getsize(path) > max_bytes:
            os.replace(path, path + ".old")
    except OSError:
        pass
    _log_file = open(path, "a", encoding="utf-8", buffering=1)


def log(msg):
    line = f"{dt.datetime.now():%Y-%m-%d %H:%M:%S} {msg}"
    if _log_file:
        _log_file.write(line + "\n")
        _log_file.flush()
    elif sys.stdout:  # None under pythonw.exe
        print(line, flush=True)


def utc_offset_seconds():
    """The local UTC offset right now, including daylight saving."""
    return int(dt.datetime.now().astimezone().utcoffset().total_seconds())


def find_port():
    ports = [p for p in list_ports.comports() if p.vid in KNOWN_VIDS]
    if not ports:
        return None
    ports.sort(key=lambda p: (p.vid != 0x1A86, p.device))  # prefer the CH340
    return ports[0].device


class StatsCollector:
    """CPU, GPU, RAM and network usage. GPU support: macOS (any GPU),
    NVIDIA via nvidia-smi (Windows/Linux), AMD/Intel on Linux via sysfs."""

    def __init__(self):
        import psutil  # imported here so the clock still works without it
        self.psutil = psutil
        psutil.cpu_percent(None)  # prime the counter
        self.last_net = self._net_bytes()
        self.last_t = time.monotonic()
        self.nvidia_temp = None  # filled in by _gpu_nvidia (one nvidia-smi call for both)
        self.gpu_method = self._pick_gpu_method()
        from r2clock_temps import TempReader
        self.temps = TempReader()
        if self.gpu_method == self._gpu_nvidia:
            self.temps.nvidia = False  # we already have the temperature from _gpu_nvidia
        self.winprocs = None
        if sys.platform == "win32":
            try:
                from r2clock_winprocs import WinProcessSampler
                self.winprocs = WinProcessSampler()
            except Exception:
                self.winprocs = None  # fall back to psutil (slower)

    def _net_bytes(self):
        rx = tx = 0
        for name, c in self.psutil.net_io_counters(pernic=True).items():
            if name.startswith(("lo", "Loopback")):
                continue
            rx += c.bytes_recv
            tx += c.bytes_sent
        return rx, tx

    def _run(self, cmd):
        flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        return subprocess.run(cmd, capture_output=True, text=True, timeout=3,
                              creationflags=flags).stdout

    def _gpu_macos(self):
        out = self._run(["ioreg", "-r", "-d", "1", "-c", "IOAccelerator"])
        vals = [int(v) for v in re.findall(r'"Device Utilization %"=(\d+)', out)]
        return max(vals) if vals else None

    def _gpu_nvidia(self):
        out = self._run(["nvidia-smi", "--query-gpu=utilization.gpu,temperature.gpu",
                         "--format=csv,noheader,nounits"])
        util, temp = [], []
        for row in out.splitlines():  # one "util, temp" row per GPU
            parts = [p.strip() for p in row.split(",")]
            if len(parts) >= 2:
                for vals, p in ((util, parts[0]), (temp, parts[1])):
                    try:
                        vals.append(float(p))
                    except ValueError:
                        pass
        self.nvidia_temp = max(temp) if temp else None
        return max(util) if util else None

    def _gpu_sysfs(self):
        vals = []
        for f in glob.glob("/sys/class/drm/card*/device/gpu_busy_percent"):
            with open(f) as fh:
                vals.append(float(fh.read().strip()))
        return max(vals) if vals else None

    def _pick_gpu_method(self):
        candidates = []
        if sys.platform == "darwin":
            candidates.append(self._gpu_macos)
        if shutil.which("nvidia-smi"):
            candidates.append(self._gpu_nvidia)
        if sys.platform.startswith("linux"):
            candidates.append(self._gpu_sysfs)
        for m in candidates:
            try:
                if m() is not None:
                    return m
            except Exception:
                pass
        return None

    def sample(self):
        now = time.monotonic()
        dt_s = max(now - self.last_t, 1e-3)
        rx, tx = self._net_bytes()
        down = max(rx - self.last_net[0], 0) / dt_s
        up = max(tx - self.last_net[1], 0) / dt_s
        self.last_net, self.last_t = (rx, tx), now

        gpu = -1
        if self.gpu_method:
            try:
                g = self.gpu_method()
                gpu = g if g is not None else -1
            except Exception:
                gpu = -1
        mem = self.psutil.virtual_memory()
        cpu_t, gpu_t = self.temps.read()
        if gpu_t is None:
            gpu_t = self.nvidia_temp
        return (self.psutil.cpu_percent(None), gpu, mem.percent,
                (mem.total - mem.available) / 1e9, mem.total / 1e9, down, up,
                cpu_t if cpu_t is not None else -1, gpu_t if gpu_t is not None else -1)

    def top_processes(self, n=3):
        """Top n apps by CPU, with processes of the same name added together.
        CPU % is per core, like Activity Monitor (can exceed 100)."""
        if self.winprocs:
            try:
                return self.winprocs.top(n)
            except Exception:
                self.winprocs = None  # fall back to psutil from now on
        totals = {}
        for p in self.psutil.process_iter(["name", "cpu_percent", "memory_info"]):
            if p.pid == 0:  # Windows "System Idle Process"
                continue
            name, cpu, mem = p.info["name"], p.info["cpu_percent"], p.info["memory_info"]
            if not name or cpu is None:
                continue
            if name.lower().endswith(".exe"):
                name = name[:-4]
            c, m = totals.get(name, (0.0, 0))
            totals[name] = (c + cpu, m + (mem.rss if mem else 0))
        rows = sorted(totals.items(), key=lambda kv: kv[1][0], reverse=True)[:n]
        return [(name, cpu, mem) for name, (cpu, mem) in rows]


def ascii_name(name, limit=31):
    name = name.replace("\u2019", "'").replace("\u2018", "'")  # curly apostrophes
    return name.encode("ascii", "replace").decode().replace("\n", " ").strip()[:limit]


def send_stats(s, collector):
    cpu, gpu, ram, used, total, down, up, cpu_t, gpu_t = collector.sample()
    lines = [f"S {cpu:.1f} {gpu:.1f} {ram:.1f} {used:.2f} {total:.1f} {down:.0f} {up:.0f}"
             f" {cpu_t:.1f} {gpu_t:.1f}"]
    top = collector.top_processes(3)
    for i in range(3):
        if i < len(top):
            name, pcpu, mem = top[i]
            lines.append(f"P {i} {pcpu:.1f} {mem / 1e6:.0f} {ascii_name(name)}")
        else:
            lines.append(f"P {i} -1 0 -")
    s.write(("\n".join(lines) + "\n").encode("ascii"))
    s.flush()


HEARTBEAT_S = 5  # the clock shows "disconnected" after ~10 s without one

VOLUME_KEYS = {"UP": "up", "DOWN": "down", "OK": "mute"}


def open_port(device):
    s = serial.Serial()
    s.port = device
    s.baudrate = BAUD
    s.timeout = 0.5
    # Keep DTR/RTS released so opening the port doesn't reset the ESP32
    # (RTS drives EN, DTR drives GPIO0 in the auto-reset circuit).
    s.dtr = False
    s.rts = False
    s.open()
    return s


def computer_name():
    """Short name shown on the clock: Mac, Windows or Linux."""
    if sys.platform == "darwin":
        return "Mac"
    if sys.platform == "win32":
        return "Windows"
    return "Linux"


def os_tag():
    """The OS sent on the "O" line, so the clock can show an Apple or Windows logo."""
    if sys.platform == "darwin":
        return "mac"
    if sys.platform == "win32":
        return "windows"
    return "linux"


def identity_lines(args):
    """Which computer the clock is on: its name and OS (also a heartbeat)."""
    return f"N {args.name}\nO {os_tag()}\n"


def send_time(s, args, echo=0):
    epoch_ms = time.time_ns() // 1_000_000
    fmt = 12 if args.twelve_hour else 24
    lines = f"T {epoch_ms} {utc_offset_seconds()} {echo} {fmt} {args.interval}\n"
    lines += identity_lines(args)
    s.write(lines.encode("ascii"))
    s.flush()


def run_session(s, args, collector):
    """Talk to one connected clock. Returns when --once is done; raises on disconnect."""
    send_time(s, args)  # push the time as soon as we connect
    last_request = started = time.monotonic()
    last_stats = 0.0
    last_heartbeat = time.monotonic()  # send_time() just sent the name
    while True:
        if args.once and time.monotonic() - started > 15:
            sys.exit("the clock did not answer")
        if collector and time.monotonic() - last_stats >= args.stats_interval:
            send_stats(s, collector)
            last_stats = time.monotonic()
        if time.monotonic() - last_heartbeat >= HEARTBEAT_S:
            # Tells the clock which computer it's on (and that it's still connected).
            s.write(identity_lines(args).encode("ascii"))
            s.flush()
            last_heartbeat = time.monotonic()
        raw = s.readline()
        if not raw:
            # No requests for a while (old firmware or a missed line): push anyway.
            if time.monotonic() - last_request > args.interval + 60:
                send_time(s, args)
                last_request = time.monotonic()
            continue
        line = raw.decode("utf-8", errors="replace").strip()
        if line.startswith("R2CLOCK SYNC"):
            parts = line.split()
            echo = parts[2] if len(parts) > 2 and parts[2].isdigit() else "0"
            send_time(s, args, echo)
            last_request = time.monotonic()
        elif line.startswith("R2CLOCK OK"):
            fields = dict(kv.split("=", 1) for kv in line.split()[2:] if "=" in kv)
            adj, since = int(fields.get("adj_ms", 0)), int(fields.get("since_s", 0))
            if since > 0:
                ppm = adj / (since * 1000) * 1e6
                log(f"synced: clock was off by {adj:+d} ms after {since} s ({ppm:+.1f} ppm)")
            else:
                log("synced")
            if args.once:
                return
        elif line.startswith("R2CLOCK KEY "):
            key = line.split()[2] if len(line.split()) > 2 else ""
            if key in VOLUME_KEYS and not args.no_volume:
                import r2clock_volume
                try:
                    level, muted = r2clock_volume.change(VOLUME_KEYS[key])
                    if level >= 0:  # show it on the clock
                        s.write(f"V {level} {int(muted)}\n".encode("ascii"))
                        s.flush()
                    log(f"volume {VOLUME_KEYS[key]}: {level}%{' (muted)' if muted else ''}")
                except Exception as e:
                    log(f"volume control failed: {e}")
            else:
                log(f"button {key}")
        elif line.startswith("R2CLOCK"):
            log(line[len("R2CLOCK "):])
        elif args.verbose and line:
            log(f"device: {line}")


def main():
    ap = argparse.ArgumentParser(description="Sync the R2 e-paper clock over USB.")
    ap.add_argument("--port", help="serial port (default: auto-detect)")
    ap.add_argument("--24h", dest="twelve_hour", action="store_false",
                    help="24-hour display (default: 12-hour with AM/PM)")
    ap.add_argument("--12h", dest="twelve_hour", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument("--interval", type=int, default=600,
                    help="how often the clock asks for the time, in seconds (default 600)")
    ap.add_argument("--once", action="store_true", help="sync once and exit")
    ap.add_argument("--list", action="store_true", help="list serial ports and exit")
    ap.add_argument("--no-stats", action="store_true", help="don't send system stats")
    ap.add_argument("--name", help="name to show on the clock (default: Mac / Windows / Linux)")
    ap.add_argument("--no-volume", action="store_true", help="don't let the dial change the volume")
    ap.add_argument("--stats-interval", type=float, default=2.0,
                    help="seconds between stats updates (default 2)")
    ap.add_argument("-v", "--verbose", action="store_true", help="print all device output")
    ap.add_argument("--log", metavar="FILE", help="write the log to FILE instead of the console")
    args = ap.parse_args()

    if args.log:
        open_log(args.log)
        log(f"r2clock_sync starting (python {sys.version.split()[0]}, {sys.platform})")

    args.name = ascii_name(args.name or computer_name())

    if args.list:
        for p in list_ports.comports():
            tag = KNOWN_VIDS.get(p.vid, "")
            print(f"{p.device:30} {tag:14} {p.description}")
        return

    collector = None
    if not (args.no_stats or args.once):
        try:
            collector = StatsCollector()
            if collector.gpu_method is None:
                log("GPU usage not available on this machine; showing n/a")
        except ImportError:
            log("psutil is missing (pip install psutil); stats screen disabled")

    waiting_logged = False
    deadline = time.monotonic() + 15 if args.once else None
    while True:
        device = args.port or find_port()
        if not device:
            if not waiting_logged:
                log("waiting for the clock to be plugged in...")
                waiting_logged = True
        else:
            try:
                with open_port(device) as s:
                    log(f"connected on {device}")
                    waiting_logged = False
                    run_session(s, args, collector)
                    return  # --once finished
            except (serial.SerialException, OSError) as e:
                log(f"disconnected ({e.__class__.__name__}); retrying")
            except Exception as e:  # keep the background service alive on odd errors
                log(f"error: {e!r}; reconnecting")
        if deadline and time.monotonic() > deadline:
            sys.exit("no clock found")
        time.sleep(2)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
    except SystemExit as e:
        if isinstance(e.code, str) and _log_file:
            log(e.code)
        raise
    except Exception:
        import traceback
        log("crashed:\n" + traceback.format_exc())
        sys.exit(1)
