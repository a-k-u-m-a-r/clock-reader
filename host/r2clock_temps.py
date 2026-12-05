"""CPU / GPU temperatures in degrees C, cross-platform, no admin rights needed.

- macOS (Apple Silicon): IOKit HID temperature sensors, via ctypes.
- Linux: psutil.sensors_temperatures() (coretemp, k10temp, amdgpu, ...).
- NVIDIA GPUs (Windows/Linux): nvidia-smi.
- Windows: LibreHardwareMonitor's local web server (port 8085), if it is running;
  otherwise CPU temperature is None.
"""
import re
import shutil
import subprocess
import sys


class TempReader:
    def __init__(self):
        self.mac = None
        if sys.platform == "darwin":
            try:
                self.mac = _MacHidSensors()
            except Exception:
                self.mac = None
        self.nvidia = sys.platform != "darwin" and shutil.which("nvidia-smi") is not None
        self.lhm = _LibreHardwareMonitor() if sys.platform == "win32" else None

    def read(self):
        """Returns (cpu_c, gpu_c); either may be None."""
        cpu = gpu = None
        try:
            if self.mac:
                cpu, gpu = self.mac.read()
            elif sys.platform.startswith("linux"):
                cpu, gpu = _linux_temps()
            elif self.lhm:
                cpu, gpu = self.lhm.read()
        except Exception:
            pass
        if gpu is None and self.nvidia:
            gpu = _nvidia_temp()
        return cpu, gpu


class _LibreHardwareMonitor:
    """Windows: reads LibreHardwareMonitor's web server (Options > Remote Web Server > Run),
    which serves its sensor tree at http://localhost:8085/data.json. LHM loads the
    kernel driver needed for CPU sensors; this only reads its numbers."""

    URL = "http://127.0.0.1:8085/data.json"
    RETRY_S = 30  # when LHM isn't running, don't knock on every stats update
    CPU_PREFERRED = ("Core (Tctl/Tdie)", "CPU Package", "Core (Tdie)", "Core (Tctl)", "Core Max")
    GPU_PREFERRED = ("GPU Core", "GPU Temperature")

    def __init__(self):
        self.next_try = 0.0

    def read(self):
        import json
        import time
        import urllib.request
        if time.monotonic() < self.next_try:
            return None, None
        try:
            with urllib.request.urlopen(self.URL, timeout=0.5) as r:
                tree = json.load(r)
        except Exception:
            self.next_try = time.monotonic() + self.RETRY_S
            return None, None
        cpu, gpu = {}, {}
        self._walk(tree, None, cpu, gpu)
        return self._pick(cpu, self.CPU_PREFERRED), self._pick(gpu, self.GPU_PREFERRED)

    def _walk(self, node, kind, cpu, gpu):
        sid = node.get("SensorId") or ""
        img = (node.get("ImageURL") or "").lower()
        if "cpu" in img or sid.startswith(("/amdcpu", "/intelcpu")):
            kind = "cpu"
        elif "nvidia" in img or "ati" in img or "gpu" in img or sid.startswith("/gpu"):
            kind = "gpu"
        is_temp = node.get("Type") == "Temperature" or "/temperature/" in sid
        if kind and is_temp and not node.get("Children"):
            v = self._value(node)
            if v is not None:
                (cpu if kind == "cpu" else gpu)[node.get("Text", "")] = v
        for child in node.get("Children") or []:
            self._walk(child, kind, cpu, gpu)

    @staticmethod
    def _value(node):
        raw = node.get("RawValue")
        if isinstance(raw, (int, float)):
            return float(raw)
        m = re.search(r"-?\d+(?:[.,]\d+)?", str(node.get("Value", "")))
        return float(m.group().replace(",", ".")) if m else None

    @staticmethod
    def _pick(temps, preferred):
        temps = {k: v for k, v in temps.items() if 0 < v < 150}
        for name in preferred:
            if name in temps:
                return temps[name]
        return max(temps.values()) if temps else None


def _linux_temps():
    import psutil
    temps = psutil.sensors_temperatures() if hasattr(psutil, "sensors_temperatures") else {}

    def hottest(names, labels=None):
        vals = []
        for n in names:
            for t in temps.get(n, []):
                if labels is None or any(t.label.startswith(l) for l in labels):
                    vals.append(t.current)
        return max(vals) if vals else None

    cpu = (hottest(["coretemp"], ["Package"]) or hottest(["k10temp", "zenpower"], ["Tctl", "Tdie"])
           or hottest(["coretemp", "k10temp", "cpu_thermal", "acpitz"]))
    gpu = hottest(["amdgpu"], ["edge"]) or hottest(["amdgpu", "nouveau", "radeon"])
    return cpu, gpu


def _nvidia_temp():
    try:
        flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        out = subprocess.run(["nvidia-smi", "--query-gpu=temperature.gpu", "--format=csv,noheader,nounits"],
                             capture_output=True, text=True, timeout=3, creationflags=flags).stdout
        vals = [float(v) for v in out.split() if v.replace(".", "").isdigit()]
        return max(vals) if vals else None
    except Exception:
        return None


class _MacHidSensors:
    """Apple Silicon temperature sensors through IOHIDEventSystemClient."""

    # Sensor names: M1 Pro/Max/Ultra use "PMU tdie*" (CPU) and "PMU TP*g" (GPU);
    # M1/M2/M3 base chips use "pACC/eACC MTR Temp Sensor*" and "GPU MTR Temp Sensor*".
    CPU_RE = re.compile(r"^(PMU tdie\d+|[pe]ACC MTR Temp Sensor\d+)$")
    GPU_RE = re.compile(r"^(PMU TP\d+g|GPU MTR Temp Sensor\d+)$")

    def __init__(self):
        import ctypes
        import ctypes.util
        from ctypes import c_bool, c_char_p, c_double, c_int, c_int32, c_int64, c_long, c_uint32, c_void_p

        self.ct = ctypes
        iokit = ctypes.cdll.LoadLibrary(ctypes.util.find_library("IOKit"))
        cf = ctypes.cdll.LoadLibrary(ctypes.util.find_library("CoreFoundation"))
        cf.CFStringCreateWithCString.restype = c_void_p
        cf.CFStringCreateWithCString.argtypes = [c_void_p, c_char_p, c_uint32]
        cf.CFNumberCreate.restype = c_void_p
        cf.CFNumberCreate.argtypes = [c_void_p, c_int, c_void_p]
        cf.CFDictionaryCreate.restype = c_void_p
        cf.CFDictionaryCreate.argtypes = [c_void_p, c_void_p, c_void_p, c_long, c_void_p, c_void_p]
        cf.CFArrayGetCount.restype = c_long
        cf.CFArrayGetCount.argtypes = [c_void_p]
        cf.CFArrayGetValueAtIndex.restype = c_void_p
        cf.CFArrayGetValueAtIndex.argtypes = [c_void_p, c_long]
        cf.CFStringGetCString.restype = c_bool
        cf.CFStringGetCString.argtypes = [c_void_p, c_char_p, c_long, c_uint32]
        cf.CFRelease.argtypes = [c_void_p]
        iokit.IOHIDEventSystemClientCreate.restype = c_void_p
        iokit.IOHIDEventSystemClientCreate.argtypes = [c_void_p]
        iokit.IOHIDEventSystemClientSetMatching.argtypes = [c_void_p, c_void_p]
        iokit.IOHIDEventSystemClientCopyServices.restype = c_void_p
        iokit.IOHIDEventSystemClientCopyServices.argtypes = [c_void_p]
        iokit.IOHIDServiceClientCopyProperty.restype = c_void_p
        iokit.IOHIDServiceClientCopyProperty.argtypes = [c_void_p, c_void_p]
        iokit.IOHIDServiceClientCopyEvent.restype = c_void_p
        iokit.IOHIDServiceClientCopyEvent.argtypes = [c_void_p, c_int64, c_int32, c_int64]
        iokit.IOHIDEventGetFloatValue.restype = c_double
        iokit.IOHIDEventGetFloatValue.argtypes = [c_void_p, c_int32]
        self.cf, self.iokit = cf, iokit

        UTF8 = 0x08000100
        self.UTF8 = UTF8

        def cfstr(s):
            return cf.CFStringCreateWithCString(None, s.encode(), UTF8)

        def cfnum(v):
            x = c_int32(v)
            return cf.CFNumberCreate(None, 3, ctypes.byref(x))  # kCFNumberSInt32Type

        kcb = c_void_p.in_dll(cf, "kCFTypeDictionaryKeyCallBacks")
        vcb = c_void_p.in_dll(cf, "kCFTypeDictionaryValueCallBacks")
        keys = (c_void_p * 2)(cfstr("PrimaryUsagePage"), cfstr("PrimaryUsage"))
        vals = (c_void_p * 2)(cfnum(0xFF00), cfnum(5))  # Apple vendor page, temperature sensors
        match = cf.CFDictionaryCreate(None, keys, vals, 2, ctypes.addressof(kcb), ctypes.addressof(vcb))

        self.client = iokit.IOHIDEventSystemClientCreate(None)
        if not self.client:
            raise OSError("no HID event system")
        iokit.IOHIDEventSystemClientSetMatching(self.client, match)

        # Work out once which services are CPU and which are GPU sensors.
        services = iokit.IOHIDEventSystemClientCopyServices(self.client)
        product = cfstr("Product")
        buf = ctypes.create_string_buffer(256)
        self.cpu_svcs, self.gpu_svcs = [], []
        for i in range(cf.CFArrayGetCount(services) if services else 0):
            svc = cf.CFArrayGetValueAtIndex(services, i)
            name = iokit.IOHIDServiceClientCopyProperty(svc, product)
            if not name or not cf.CFStringGetCString(name, buf, 256, UTF8):
                continue
            n = buf.value.decode(errors="replace")
            if self.CPU_RE.match(n):
                self.cpu_svcs.append(svc)
            elif self.GPU_RE.match(n):
                self.gpu_svcs.append(svc)
        self.services = services  # keep the array (and the services) alive
        if not self.cpu_svcs and not self.gpu_svcs:
            raise OSError("no known temperature sensors")

    def _hottest(self, svcs):
        vals = []
        for svc in svcs:
            ev = self.iokit.IOHIDServiceClientCopyEvent(svc, 15, 0, 0)  # 15 = temperature event
            if ev:
                v = self.iokit.IOHIDEventGetFloatValue(ev, 15 << 16)
                self.cf.CFRelease(ev)
                if 0 < v < 150:
                    vals.append(v)
        return max(vals) if vals else None

    def read(self):
        return self._hottest(self.cpu_svcs), self._hottest(self.gpu_svcs)
