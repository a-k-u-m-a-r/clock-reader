"""Fast per-process CPU and memory on Windows, for the clock's "top processes" screen.

psutil looks up each process separately, which on Windows costs about 1.5 ms of
CPU per process: around half a second for a normal desktop, every stats update.
Here one NtQuerySystemInformation(SystemProcessInformation) call returns the
name, CPU times and working set of every process at once. That takes a few
milliseconds and needs no admin rights.
"""
import ctypes
import time
from ctypes import wintypes

_SystemProcessInformation = 5
_STATUS_INFO_LENGTH_MISMATCH = 0xC0000004


class _UNICODE_STRING(ctypes.Structure):
    _fields_ = [("Length", wintypes.USHORT), ("MaximumLength", wintypes.USHORT),
                ("Buffer", ctypes.c_void_p)]


class _SYSTEM_PROCESS_INFORMATION(ctypes.Structure):
    # Leading part of the documented structure: everything up to WorkingSetSize.
    _fields_ = [
        ("NextEntryOffset", wintypes.ULONG),
        ("NumberOfThreads", wintypes.ULONG),
        ("WorkingSetPrivateSize", ctypes.c_longlong),
        ("HardFaultCount", wintypes.ULONG),
        ("NumberOfThreadsHighWatermark", wintypes.ULONG),
        ("CycleTime", ctypes.c_ulonglong),
        ("CreateTime", ctypes.c_longlong),
        ("UserTime", ctypes.c_longlong),     # 100 ns units
        ("KernelTime", ctypes.c_longlong),   # 100 ns units
        ("ImageName", _UNICODE_STRING),
        ("BasePriority", wintypes.LONG),
        ("UniqueProcessId", ctypes.c_void_p),
        ("InheritedFromUniqueProcessId", ctypes.c_void_p),
        ("HandleCount", wintypes.ULONG),
        ("SessionId", wintypes.ULONG),
        ("UniqueProcessKey", ctypes.c_size_t),
        ("PeakVirtualSize", ctypes.c_size_t),
        ("VirtualSize", ctypes.c_size_t),
        ("PageFaultCount", wintypes.ULONG),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),  # what psutil calls rss
    ]


class WinProcessSampler:
    def __init__(self):
        self._query = ctypes.WinDLL("ntdll").NtQuerySystemInformation
        self._query.restype = ctypes.c_ulong  # NTSTATUS, compared as unsigned
        self._query.argtypes = [ctypes.c_int, ctypes.c_void_p, wintypes.ULONG,
                                ctypes.POINTER(wintypes.ULONG)]
        self._buf = ctypes.create_string_buffer(512 * 1024)
        self._last = {}       # (pid, create_time) -> cpu time in 100 ns units
        self._last_t = None
        self.top(1)           # prime, so the first real call has CPU deltas

    def _snapshot(self):
        """Yields (pid, create_time, name, cpu_100ns, working_set) for every process."""
        needed = wintypes.ULONG(0)
        while True:
            status = self._query(_SystemProcessInformation, self._buf, len(self._buf),
                                 ctypes.byref(needed))
            if status != _STATUS_INFO_LENGTH_MISMATCH:
                break
            self._buf = ctypes.create_string_buffer(max(needed.value, len(self._buf)) + 64 * 1024)
        if status != 0:
            raise OSError(f"NtQuerySystemInformation failed: 0x{status:08X}")
        base, offset = ctypes.addressof(self._buf), 0
        while True:
            e = _SYSTEM_PROCESS_INFORMATION.from_address(base + offset)
            pid = e.UniqueProcessId or 0
            name = (ctypes.wstring_at(e.ImageName.Buffer, e.ImageName.Length // 2)
                    if e.ImageName.Buffer and e.ImageName.Length else "")
            yield pid, e.CreateTime, name, e.UserTime + e.KernelTime, e.WorkingSetSize
            if not e.NextEntryOffset:
                break
            offset += e.NextEntryOffset

    def top(self, n=3):
        """Top n apps by CPU, same-name processes added together, ".exe" dropped.
        Returns [(name, cpu_percent_of_one_core, memory_bytes)], like psutil's version."""
        now = time.monotonic()
        wall_100ns = (now - self._last_t) * 1e7 if self._last_t else 0
        current, totals = {}, {}
        for pid, created, name, cpu, mem in self._snapshot():
            if pid == 0 or not name:  # System Idle Process
                continue
            key = (pid, created)
            current[key] = cpu
            prev = self._last.get(key)
            pct = (cpu - prev) / wall_100ns * 100 if (prev is not None and wall_100ns > 0) else 0.0
            if name.lower().endswith(".exe"):
                name = name[:-4]
            c, m = totals.get(name, (0.0, 0))
            totals[name] = (c + max(pct, 0.0), m + mem)
        self._last, self._last_t = current, now
        rows = sorted(totals.items(), key=lambda kv: kv[1][0], reverse=True)[:n]
        return [(name, cpu, mem) for name, (cpu, mem) in rows]
