"""System volume control: macOS, Windows and Linux, no extra packages."""
import re
import shutil
import subprocess
import sys

STEP = 6  # percent per dial click (Windows uses its own 2% media-key step)


def _run(cmd):
    flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    return subprocess.run(cmd, capture_output=True, text=True, timeout=3, creationflags=flags).stdout.strip()


def change(action):
    """action: 'up', 'down' or 'mute' (toggle).
    Returns (level, muted): level 0-100, or -1 if it can't be read."""
    if sys.platform == "darwin":
        if action == "mute":
            body = "set volume output muted (not (output muted of (get volume settings)))"
        else:
            delta = STEP if action == "up" else -STEP
            body = (f"set v to (output volume of (get volume settings)) + ({delta})\n"
                    "if v > 100 then set v to 100\n"
                    "if v < 0 then set v to 0\n"
                    "set volume output volume v without output muted")
        out = _run(["osascript", "-e", body + "\n"
                    "set s to get volume settings\n"
                    "return ((output volume of s) as string) & \",\" & ((output muted of s) as string)"])
        level, _, muted = out.partition(",")
        return (int(level) if level.isdigit() else -1), muted == "true"

    if sys.platform == "win32":
        # Media keys also show Windows' own volume pop-up.
        import ctypes
        vk = {"up": 0xAF, "down": 0xAE, "mute": 0xAD}[action]  # VK_VOLUME_UP/DOWN/MUTE
        user32 = ctypes.windll.user32
        for _ in range(STEP // 2 if action != "mute" else 1):
            user32.keybd_event(vk, 0, 0, 0)
            user32.keybd_event(vk, 0, 2, 0)  # KEYEVENTF_KEYUP
        return -1, False

    # Linux: PipeWire (wpctl), PulseAudio (pactl), then ALSA (amixer).
    sign = "+" if action == "up" else "-"
    if shutil.which("wpctl"):
        sink = "@DEFAULT_AUDIO_SINK@"
        if action == "mute":
            _run(["wpctl", "set-mute", sink, "toggle"])
        else:
            _run(["wpctl", "set-volume", "-l", "1.0", sink, f"{STEP}%{sign}"])
        out = _run(["wpctl", "get-volume", sink])  # "Volume: 0.45 [MUTED]"
        m = re.search(r"([\d.]+)", out)
        return (round(float(m.group(1)) * 100) if m else -1), "MUTED" in out
    if shutil.which("pactl"):
        sink = "@DEFAULT_SINK@"
        if action == "mute":
            _run(["pactl", "set-sink-mute", sink, "toggle"])
        else:
            _run(["pactl", "set-sink-volume", sink, f"{sign}{STEP}%"])
        m = re.search(r"(\d+)%", _run(["pactl", "get-sink-volume", sink]))
        return (int(m.group(1)) if m else -1), "yes" in _run(["pactl", "get-sink-mute", sink])
    if shutil.which("amixer"):
        arg = "toggle" if action == "mute" else f"{STEP}%{sign}"
        out = _run(["amixer", "sset", "Master", arg])  # "... [45%] ... [on]"
        m = re.search(r"\[(\d+)%\]", out)
        return (int(m.group(1)) if m else -1), "[off]" in out
    return -1, False
