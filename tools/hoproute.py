"""Automatic next-hop selection for e5_node.py: the firmware's C++ router (lib/hoplink/route.h) through ctypes.

The shared library is compiled on first use (and again whenever a source file is newer) with the system C++
compiler into .pio/native/, so a Mac or a Pi runs exactly the routing code that the ESP32 and Wio-E5
firmware run.
"""

import ctypes
import fcntl
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = [ROOT / "lib/hoplink" / n for n in ("link.cpp", "hmac_sha256.cpp", "route.cpp")] + [
    ROOT / "tools/hoplink_c.cpp"]
HEADERS = [ROOT / "lib/hoplink" / n for n in ("link.h", "hmac_sha256.h", "route.h")]
LIB = ROOT / ".pio/native" / ("libhoplink.dylib" if sys.platform == "darwin" else "libhoplink.so")

T_BEACON, T_SOLICIT = 0x12, 0x13
ROLES = {"station": 0, "relay": 1, "gateway": 2}


def _build():
    """Compiles the library if a source is newer. Several nodes may start at once: one builds under a lock,
    into a temporary file renamed into place, so nobody loads a half-written library."""
    newest = max(p.stat().st_mtime for p in SOURCES + HEADERS)
    if LIB.exists() and LIB.stat().st_mtime >= newest:
        return
    LIB.parent.mkdir(parents=True, exist_ok=True)
    with open(LIB.with_suffix(".lock"), "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if LIB.exists() and LIB.stat().st_mtime >= newest:
            return  # another node built it while we waited
        tmp = LIB.with_name(f"{LIB.name}.{os.getpid()}.tmp")
        subprocess.run(["c++", "-std=c++17", "-O2", "-shared", "-fPIC", "-I", str(ROOT / "lib/hoplink"),
                        *map(str, SOURCES), "-o", str(tmp)], check=True)
        os.replace(tmp, LIB)


def _load():
    _build()
    lib = ctypes.CDLL(str(LIB))
    vp, u8p, sz, u64 = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64
    sig = {
        "hl_new": ([ctypes.c_int, ctypes.c_int, ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32, ctypes.c_uint32], vp),
        "hl_free": ([vp], None),
        "hl_frame": ([vp, u8p, sz, u8p, sz, ctypes.c_float, u64], ctypes.c_int),
        "hl_attempt": ([vp, ctypes.c_int, ctypes.c_int, u64], None),
        "hl_data_from_parent": ([vp, u64], None),
        "hl_parent": ([vp], ctypes.c_int),
        "hl_accepts": ([vp], ctypes.c_int),
        "hl_cost": ([vp], ctypes.c_int),
        "hl_hops": ([vp], ctypes.c_int),
        "hl_epoch": ([vp], ctypes.c_uint32),
        "hl_neighbors": ([vp, u64], ctypes.c_int),
        "hl_poll": ([vp, u64, u8p, sz, ctypes.c_char_p, sz], sz),
        "hl_take_change": ([vp], ctypes.c_int),
        "hl_reason": ([vp], ctypes.c_char_p),
    }
    for name, (args, res) in sig.items():
        fn = getattr(lib, name)
        fn.argtypes, fn.restype = args, res
    return lib


class Router:
    """role: 'station' | 'relay' | 'gateway'. Times are milliseconds on a monotonic clock."""

    def __init__(self, me, role, key, beacon_period_s=120, fixed_parent=None, gateway_boot=0, seed=1):
        self.lib = _load()
        self.key = bytes(key)
        self.r = self.lib.hl_new(me, ROLES[role], int(beacon_period_s * 1000),
                                 -1 if fixed_parent is None else fixed_parent, gateway_boot & 0xFFFFFFFF,
                                 seed & 0xFFFFFFFF)

    def __del__(self):
        if getattr(self, "r", None):
            self.lib.hl_free(self.r)
            self.r = None

    def frame(self, buf, snr, now_ms):
        """Returns T_BEACON / T_SOLICIT if the frame was routing traffic (consumed), else 0."""
        return self.lib.hl_frame(self.r, bytes(buf), len(buf), self.key, len(self.key), float(snr), int(now_ms))

    def attempt(self, nb, acked, now_ms):
        self.lib.hl_attempt(self.r, nb, 1 if acked else 0, int(now_ms))

    def data_from_parent(self, now_ms):
        self.lib.hl_data_from_parent(self.r, int(now_ms))

    def poll(self, now_ms):
        """A BEACON or SOLICIT to transmit now, or b''."""
        out = ctypes.create_string_buffer(64)
        n = self.lib.hl_poll(self.r, int(now_ms), self.key, len(self.key), out, 64)
        return out.raw[:n]

    def take_change(self):
        return bool(self.lib.hl_take_change(self.r))

    def parent(self):
        p = self.lib.hl_parent(self.r)
        return None if p < 0 else p

    def accepts(self):
        return bool(self.lib.hl_accepts(self.r))

    def cost(self):
        return self.lib.hl_cost(self.r)

    def hops(self):
        return self.lib.hl_hops(self.r)

    def epoch(self):
        return self.lib.hl_epoch(self.r)

    def neighbors(self, now_ms):
        return self.lib.hl_neighbors(self.r, int(now_ms))

    def reason(self):
        return self.lib.hl_reason(self.r).decode()
