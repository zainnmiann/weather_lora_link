#!/usr/bin/env python3
"""Three-board desk test of the standalone relay firmware (relay_fw: relay_src -> relay -> gateway_usb_desk).

Logs the USB serial of every board for --minutes, then checks the gateway's DELIVERED lines against what the
source queued: nothing lost, nothing twice, in order, and every reading crossed exactly one relay (hops == 1).

  /Library/Developer/CommandLineTools/usr/bin/python3 tools/desk_check.py \
      --source dev:lora1 --relay dev:lora2 --gateway dev:lora3 --minutes 15

Ports are /dev/cu.* paths, dev:<name> or sn:<USB serial> (tools/ports.py). Logs go to --out (default
range_tests/chain_runs/<timestamp>_desk/). Needs pyserial (the Command Line Tools python has it).
"""
import argparse
import json
import os
import re
import sys
import threading
import time

import serial

sys.path.insert(0, os.path.dirname(__file__))
import ports  # noqa: E402


def reader(name, path, out_dir, stop, lines):
    with serial.Serial(path, 115200, timeout=0.02, dsrdtr=False, rtscts=False) as s, \
            open(os.path.join(out_dir, name + ".log"), "w") as f:
        t0 = time.monotonic()
        buf = b""
        while not stop.is_set():
            buf += s.read(max(1, s.in_waiting))  # stamp lines as they arrive (not in 512-byte blocks)
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode("utf-8", "replace").rstrip("\r")
                stamp = f"{time.monotonic() - t0:9.3f}s "
                f.write(stamp + line + "\n")
                f.flush()
                lines[name].append(line)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--source")
    ap.add_argument("--relay")
    ap.add_argument("--gateway")
    ap.add_argument("--minutes", type=float, default=15)
    ap.add_argument("--out")
    ap.add_argument("--analyze", help="skip logging: check the logs already in this directory")
    a = ap.parse_args()

    lines = {"source": [], "relay": [], "gateway": []}
    if a.analyze:
        out = a.analyze
        for name in lines:
            with open(os.path.join(out, name + ".log")) as f:
                lines[name] = [l.rstrip("\n").split(" ", 1)[-1].lstrip() for l in f]
    else:
        out = a.out or os.path.join(os.path.dirname(__file__), "..", "range_tests", "chain_runs",
                                    time.strftime("%Y%m%d_%H%M") + "_desk")
        os.makedirs(out, exist_ok=True)
        stop = threading.Event()
        threads = []
        for name, spec in (("source", a.source), ("relay", a.relay), ("gateway", a.gateway)):
            t = threading.Thread(target=reader, args=(name, ports.resolve(spec), out, stop, lines), daemon=True)
            t.start()
            threads.append(t)
        print(f"logging to {out} for {a.minutes:g} min (replug / reset the boards now if they were already running)")
        try:
            time.sleep(a.minutes * 60)
        except KeyboardInterrupt:
            pass
        stop.set()
        for t in threads:
            t.join()

    q = [(int(m.group(1)), int(m.group(2))) for l in lines["source"]
         if (m := re.search(r"test reading: .* boot (\d+) seq (\d+) queued", l))]
    boot = q[-1][0] if q else None  # the source board's boot during this window
    queued = [seq for b, seq in q if b == boot]
    allgot = []
    for l in lines["gateway"]:
        if "DELIVERED " in l:
            try:
                allgot.append(json.loads(l[l.index("DELIVERED ") + len("DELIVERED "):]))
            except ValueError:
                pass
    stale = [g for g in allgot if g["boot"] != boot]  # readings of an earlier run of the source board
    got = [g for g in allgot if g["boot"] == boot]
    seqs = [g["seq"] for g in got]
    dups = len(seqs) - len(set(seqs))
    missing = [s_ for s_ in queued if s_ not in set(seqs)]
    in_flight = missing[-1:] if missing and missing[-1] == queued[-1] else []  # newest one may still be on its way
    lost = [s_ for s_ in missing if s_ not in in_flight]
    hops = sorted({g["hops"] for g in got})
    last_from = sorted({g["last_hop_from"] for g in got})
    ordered = seqs == sorted(seqs)
    routes = [l for l in lines["source"] + lines["relay"] + lines["gateway"] if "route:" in l and "next hop" in l]

    print(f"\nsource boot {boot}: queued {len(queued)}, gateway delivered {len(seqs)}, duplicates {dups}, "
          f"lost {lost}, in flight {in_flight}; stale readings from an earlier boot: {len(stale)}")
    print(f"hops seen {hops} (expect [1]), last hop from node {last_from} (expect [3]), in order {ordered}")
    print(f"route lines logged: {len(routes)}")
    ok = bool(queued) and not lost and not dups and ordered and hops == [1] and last_from == [3]
    print("RESULT:", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
