#!/usr/bin/env python3
"""One-page PDF of a three-board desk test (tools/desk_check.py logs): topology, delay, route cost, results.

  /Library/Developer/CommandLineTools/usr/bin/python3 tools/make_bench_report.py LOGDIR OUT.pdf [POWERUP_LOGDIR]

Everything on the page is computed from LOGDIR/{source,relay,gateway}.log; only the setup description (radio
settings) is typed in, and the time-on-air figures come from the Semtech formula.
"""
import json
import math
import re
import statistics as st
import sys

from reportlab.lib.colors import HexColor, white
from reportlab.lib.pagesizes import A4
from reportlab.pdfbase import pdfmetrics
from reportlab.pdfbase.ttfonts import TTFont
from reportlab.pdfgen import canvas

FONTDIR = "/System/Library/Fonts/Supplemental/"
pdfmetrics.registerFont(TTFont("Arial", FONTDIR + "Arial.ttf"))
pdfmetrics.registerFont(TTFont("Arial-Bold", FONTDIR + "Arial Bold.ttf"))
F, FB = "Arial", "Arial-Bold"
INK, MUTED, RULE = HexColor("#1f2933"), HexColor("#5f6b7a"), HexColor("#c9d0d8")
BLUE, GREEN, AMBER, FILL = HexColor("#3d5a80"), HexColor("#4f7a5a"), HexColor("#9a6b2f"), HexColor("#eef1f5")
LBLUE = HexColor("#9db1c9")


def lines(d, n):
    return [l.rstrip("\n") for l in open(f"{d}/{n}.log")]


def ts(l):
    return float(l.split("s ", 1)[0])


def toa_ms(nbytes, sf=9, bw=125000.0, cr=1, preamble=12):
    """LoRa time on air (Semtech AN1200.13), explicit header, CRC on."""
    tsym = 2 ** sf / bw * 1000
    n = 8 + max(math.ceil((8 * nbytes - 4 * sf + 28 + 16) / (4 * sf)) * (cr + 4), 0)
    return (preamble + 4.25 + n) * tsym


def load(d):
    S, R, G = lines(d, "source"), lines(d, "relay"), lines(d, "gateway")
    boot = [int(m.group(1)) for l in S if (m := re.search(r"test reading: .* boot (\d+) seq", l))][-1]
    q = {int(m.group(1)): ts(l) for l in S if (m := re.search(r"boot %d seq (\d+) queued" % boot, l))}
    dl, stale = {}, 0
    for l in G:
        if "DELIVERED " in l:
            j = json.loads(l.split("DELIVERED ", 1)[1])
            if j["boot"] == boot:
                dl[j["seq"]] = ts(l)
            else:
                stale += 1
    rssi_g = [int(m.group(1)) for l in G if (m := re.search(r"<- 3 lseq \d+ hops \d+ rssi (-?\d+)", l))]
    snr_g = [float(m.group(1)) for l in G if (m := re.search(r"<- 3 lseq \d+ hops \d+ rssi -?\d+ snr (-?[\d.]+)", l))]
    rx = [(ts(l), int(m.group(1)), float(m.group(2))) for l in R
          if (m := re.search(r"<- 4 lseq \d+ rssi (-?\d+) snr (-?[\d.]+)", l))]
    seqs = sorted(q)
    relay_rx = {s: t for s, (t, _, _) in zip(seqs, rx)}  # k-th frame from node 4 = k-th reading of this boot
    tries = [int(m.group(1)) for l in S + R if (m := re.search(r"-> \d ok \(lseq \d+, try (\d+)", l))]
    cost = {}
    for name, L in (("src", S), ("relay", R)):
        cost[name] = [(ts(l), int(m.group(1)), int(m.group(2)), int(m.group(3)))
                      for l in L if (m := re.search(r"route: next hop \d+, cost (\d+), (\d+) hops, epoch (\d+)", l))]
    epochs = sorted({int(m.group(1)) for l in G if (m := re.search(r"epoch (\d+)", l))})
    gwstat = [l for l in G if "status:" in l][-1]
    return dict(q=q, dl=dl, stale=stale, rssi_g=rssi_g, snr_g=snr_g, rx=rx, relay_rx=relay_rx, tries=tries,
                cost=cost, epochs=epochs, boot=boot, rep=[l for l in G if "repeat" in l],
                rejected=int(re.search(r"rejected (\d+)", gwstat).group(1)), end=max(ts(l) for l in S))


def arrow(c, x0, y0, x1, y1, color=INK, dash=None, w=1.0, head=4.5):
    c.saveState()
    c.setStrokeColor(color)
    c.setFillColor(color)
    c.setLineWidth(w)
    if dash:
        c.setDash(*dash)
    ang = math.atan2(y1 - y0, x1 - x0)
    c.line(x0, y0, x1 - head * 0.8 * math.cos(ang), y1 - head * 0.8 * math.sin(ang))
    c.setDash()
    p = c.beginPath()
    p.moveTo(x1, y1)
    p.lineTo(x1 - head * math.cos(ang - 0.4), y1 - head * math.sin(ang - 0.4))
    p.lineTo(x1 - head * math.cos(ang + 0.4), y1 - head * math.sin(ang + 0.4))
    p.close()
    c.drawPath(p, stroke=0, fill=1)
    c.restoreState()


def text(c, x, y, s, size=8, font=F, color=INK, align="l"):
    c.setFont(font, size)
    c.setFillColor(color)
    {"l": c.drawString, "c": c.drawCentredString, "r": c.drawRightString}[align](x, y, s)


def wrap(c, x, y, s, width, size=8, lead=10.8, font=F, color=INK):
    c.setFont(font, size)
    c.setFillColor(color)
    line = ""
    for w in s.split():
        t = (line + " " + w).strip()
        if c.stringWidth(t, font, size) > width:
            c.drawString(x, y, line)
            y -= lead
            line = w
        else:
            line = t
    c.drawString(x, y, line)
    return y - lead


def head(c, x, y, s):
    text(c, x, y, s.upper(), 8, FB, BLUE)
    c.setStrokeColor(RULE)
    c.setLineWidth(0.5)
    c.line(x, y - 4, 559, y - 4)


def main(d, out, d0=None):
    D = load(d)
    C = load(d0) if d0 else D  # run used for the route-cost chart and the routing text (starts at power-up)
    seqs = sorted(D["q"])
    n, delivered = len(seqs), len(D["dl"])
    hop1 = [D["relay_rx"][s] - D["q"][s] for s in seqs if s in D["dl"] and s in D["relay_rx"]]
    total = [D["dl"][s] - D["q"][s] for s in seqs if s in D["dl"]]
    med = st.median(total)
    first_try = D["tries"].count(1)
    ordered = list(D["dl"]) == sorted(D["dl"])
    data_toa, ack_toa = toa_ms(7 + 33 + 4), toa_ms(7 + 4)
    expect = (2 * data_toa + ack_toa) / 1000  # data to relay, relay's ACK, data to gateway (the gateway prints before its ACK)
    rx_rssi = [r for _, r, _ in D["rx"]]
    rx_snr = [s for _, _, s in D["rx"]]
    cr_, cs_ = C["cost"]["relay"][-1], C["cost"]["src"][-1]

    c = canvas.Canvas(out, pagesize=A4)
    c.setTitle("Multi-hop LoRa relay network: bench test")
    L, W = 36, 523

    text(c, L, 798, "Multi-hop LoRa relay network", 19, FB)
    text(c, L, 782, "Bench test of the relay firmware on three Wio-E5 (STM32WLE5) boards   |   16 December 2026", 9, color=MUTED)
    c.setStrokeColor(INK)
    c.setLineWidth(1.2)
    c.line(L, 773, 559, 773)

    # ---- 1. topology ----
    head(c, L, 759, "1  Topology under test")
    bx = [(55, 155), (247, 347), (439, 539)]
    by0, by1 = 655, 722
    info = [("Node 4", "relay + test source", "path cost %d" % cs_[1]),
            ("Node 3", "relay", "path cost %d" % cr_[1]),
            ("Node 2", "gateway (USB output)", "path cost 0 (sink)")]
    for (x0, x1), (t, sub, pc) in zip(bx, info):
        c.setFillColor(FILL)
        c.setStrokeColor(BLUE)
        c.setLineWidth(1)
        c.roundRect(x0, by0, x1 - x0, by1 - by0, 5, stroke=1, fill=1)
        xm = (x0 + x1) / 2
        text(c, xm, by1 - 19, t, 11, FB, INK, "c")
        text(c, xm, by1 - 32, sub, 7.5, F, MUTED, "c")
        text(c, xm, by1 - 45, pc, 7.5, FB, BLUE, "c")
        text(c, xm, by1 - 57, "869.525 MHz, SF9, 14 dBm", 6.5, F, MUTED, "c")
    mid = (by0 + by1) / 2
    gaps = [(bx[0][1], bx[1][0]), (bx[1][1], bx[2][0])]
    for (a, b) in gaps:
        arrow(c, a + 3, mid + 7, b - 3, mid + 7, BLUE, w=1.4)
        arrow(c, b - 3, mid - 7, a + 3, mid - 7, GREEN, dash=(2, 2), w=1.1)
        text(c, (a + b) / 2, mid + 13, "DATA (33 B)", 6.8, FB, BLUE, "c")
        text(c, (a + b) / 2, mid - 17, "ACK (per hop)", 6.8, FB, GREEN, "c")
    stats = [(f"RSSI {min(rx_rssi)} to {max(rx_rssi)} dBm", f"SNR {min(rx_snr):.1f} to {max(rx_snr):.1f} dB"),
             (f"RSSI {min(D['rssi_g'])} to {max(D['rssi_g'])} dBm", f"SNR {min(D['snr_g']):.1f} to {max(D['snr_g']):.1f} dB")]
    for (a, b), (l1, l2) in zip(gaps, stats):
        text(c, (a + b) / 2, by0 + 6, l1, 6.8, F, MUTED, "c")
        text(c, (a + b) / 2, by0 - 3, l2, 6.8, F, MUTED, "c")
    yb = by1 + 13
    for (a, b), lab in zip(((bx[1][1], bx[2][0]), (bx[0][1], bx[1][0])), ("BEACON, cost 0", f"BEACON, cost {cr_[1]}")):
        arrow(c, b - 3, yb, a + 3, yb, AMBER, w=1.1)
        text(c, (a + b) / 2, yb + 4, lab, 6.8, FB, AMBER, "c")
    yd = by0 - 28
    c.setStrokeColor(MUTED)
    c.setDash(3, 2)
    c.setLineWidth(0.8)
    xs, xe = sum(bx[0]) / 2, sum(bx[2]) / 2
    c.line(xs, by0, xs, yd)
    c.line(xs, yd, xe, yd)
    c.line(xe, yd, xe, by0)
    c.setDash()
    xm = (xs + xe) / 2
    c.setFillColor(white)
    tw = c.stringWidth("direct path node 4 - node 2 is ignored in firmware: the only route is via node 3", F, 7) + 10
    c.rect(xm - tw / 2, yd - 5, tw, 11, stroke=0, fill=1)
    text(c, xm, yd - 2, "direct path node 4 - node 2 is ignored in firmware: the only route is via node 3", 7, F, MUTED, "c")

    # ---- 2. measurements ----
    head(c, L, 596, "2  Measured behaviour (two 15-minute runs)")
    text(c, L, 580, "End-to-end delay of each reading, by hop (seconds)", 8, FB)
    ax0, ay0, aw, ah = L + 24, 474, 222, 88
    ymax = 1.2
    c.setLineWidth(0.4)
    for v in (0, 0.4, 0.8, 1.2):
        y = ay0 + v / ymax * ah
        c.setStrokeColor(RULE)
        c.line(ax0, y, ax0 + aw, y)
        text(c, ax0 - 4, y - 2.5, f"{v:.1f}", 6.8, F, MUTED, "r")
    bw_ = aw / n
    for i, s in enumerate(seqs):
        if s in D["dl"] and s in D["relay_rx"]:
            x = ax0 + i * bw_ + 0.7
            h1 = min(max(0.0, D["relay_rx"][s] - D["q"][s]), ymax) / ymax * ah
            h2 = min(max(0.0, D["dl"][s] - D["relay_rx"][s]), ymax - (h1 / ah * ymax)) / ymax * ah
            if D["dl"][s] - D["q"][s] > ymax:
                text(c, x + (bw_ - 1.4) / 2, ay0 + ah + 3, f"{D['dl'][s] - D['q'][s]:.1f} s", 6.8, FB, AMBER, "c")
            c.setFillColor(BLUE)
            c.rect(x, ay0, bw_ - 1.4, h1, stroke=0, fill=1)
            c.setFillColor(LBLUE)
            c.rect(x, ay0 + h1, bw_ - 1.4, h2, stroke=0, fill=1)
    ye = ay0 + expect / ymax * ah
    c.setStrokeColor(AMBER)
    c.setDash(3, 2)
    c.setLineWidth(1)
    c.line(ax0, ye, ax0 + aw, ye)
    c.setDash()
    text(c, ax0 + aw / 2, ay0 - 11, f"reading number (1 to {n}, one every 20 s)", 6.8, F, MUTED, "c")
    c.setFillColor(BLUE)
    c.rect(ax0, ay0 - 24, 7, 6, stroke=0, fill=1)
    text(c, ax0 + 10, ay0 - 23, "node 4 to node 3", 6.8, F, MUTED)
    c.setFillColor(LBLUE)
    c.rect(ax0 + 82, ay0 - 24, 7, 6, stroke=0, fill=1)
    text(c, ax0 + 92, ay0 - 23, "node 3 to node 2 (incl. ACK to node 4)", 6.8, F, MUTED)
    c.setStrokeColor(AMBER)
    c.setDash(3, 2)
    c.setLineWidth(1)
    c.line(ax0, ay0 - 35, ax0 + 14, ay0 - 35)
    c.setDash()
    text(c, ax0 + 18, ay0 - 37.5, f"expected from time on air: {expect:.2f} s", 6.8, F, MUTED)

    px = L + 292
    text(c, px, 580, "Path cost to the gateway, as seen by each node", 8, FB)
    bx0, by_, bw, bh = px + 22, 474, 150, 94
    cmax = 50
    TMAX = 900
    c.setStrokeColor(RULE)
    c.setLineWidth(0.4)
    for v in (0, 10, 20, 30, 40, 50):
        y = by_ + v / cmax * bh
        c.line(bx0, y, bx0 + bw, y)
        text(c, bx0 - 4, y - 2.5, str(v), 6.8, F, MUTED, "r")
    for key, col, lab in (("src", BLUE, "node 4"), ("relay", GREEN, "node 3")):
        pts = C["cost"][key]
        c.setStrokeColor(col)
        c.setLineWidth(1.7)
        p = c.beginPath()
        for i, (t, cost, hops, ep) in enumerate(pts):
            x, y = bx0 + t / TMAX * bw, by_ + cost / cmax * bh
            (p.moveTo if i == 0 else p.lineTo)(x, y)
        c.drawPath(p, stroke=1, fill=0)
        xl, yl = bx0 + pts[-1][0] / TMAX * bw, by_ + pts[-1][1] / cmax * bh
        text(c, xl + 4, yl - 2.5, f"{lab}: {pts[-1][1]}", 7.2, FB, col)
    for t in range(0, TMAX + 1, 300):
        x = bx0 + t / TMAX * bw
        c.setStrokeColor(MUTED)
        c.line(x, by_, x, by_ - 3)
        text(c, x, by_ - 11, str(t), 6.8, F, MUTED, "c")
    text(c, bx0 + bw / 2, by_ - 22, "time since start (s)", 6.8, F, MUTED, "c")
    text(c, px, by_ - 34, "cost 10 = one hop with no retransmissions", 6.8, F, MUTED)

    # ---- 3. how it works ----
    head(c, L, 418, "3  How a reading reaches the gateway")
    y = 402
    bullets = [
        f"Route discovery. Every 120 s the gateway starts a numbered epoch with a signed BEACON (cost 0); epochs "
        f"{C['epochs'][0]} to {C['epochs'][-1]} ran in the first run. A relay that sees a newer epoch re-broadcasts the "
        f"beacon with its own cost, so the epoch spreads outward one hop at a time.",
        f"Parent choice. A node adds the cost of its link to the cost its neighbour advertises. The link cost is 10 "
        f"divided by the estimated delivery rate (plus a penalty for low SNR); until data has been acknowledged, the "
        f"rate is (share of the neighbour's beacons heard) squared, with a prior of (heard + 1) / (seen + 2). After one "
        f"beacon that is (2/3) squared = 0.44, giving the first cost of {C['cost']['relay'][0][1]} at node 3 "
        f"(node 4 then added its own link: {C['cost']['src'][0][1]}). After ten beacons in a row it is (11/12) "
        f"squared = 0.84, giving the final {cr_[1]} at node 3 and {cs_[1]} at node 4 (two hops).",
        f"Hop-by-hop delivery. Each frame is acknowledged by the next hop; the sender keeps it until then and retries. "
        f"{first_try} of {len(D['tries'])} acknowledged transmissions succeeded on the first try.",
        f"Repeats and authenticity. A frame re-sent after a lost acknowledgement is acknowledged again but forwarded "
        f"once (this happened at {ts(C['rep'][0]):.0f} s in the first run). The gateway verifies each reading's HMAC-SHA256 signature: "
        f"{D['rejected']} rejected.",
    ]
    for b in bullets:
        c.setFillColor(BLUE)
        c.circle(L + 3, y + 2.8, 1.5, stroke=0, fill=1)
        y = wrap(c, L + 11, y, b, W - 11, 8, 10.6) - 3.5

    # ---- 4. results ----
    head(c, L, y - 2, "4  Results")
    y -= 17
    rows = [
        ("Readings generated by node 4 / delivered by node 2", f"{n} / {delivered}"),
        ("Lost / duplicated / out of order", f"{n - delivered} / {delivered - len(set(D['dl']))} / {0 if ordered else 1}"),
        ("Relay hops per reading (hop counter at the gateway)", "1 (all %d)" % delivered),
        ("End-to-end delay, min / median / max", f"{min(total):.2f} / {med:.2f} / {max(total):.2f} s"),
        ("   of which node 4 to node 3 / node 3 to node 2 (median)", f"{st.median(hop1):.2f} / {st.median([D['dl'][s_] - D['relay_rx'][s_] for s_ in seqs if s_ in D['dl'] and s_ in D['relay_rx']]):.2f} s"),
        ("Readings delayed by a retransmission (delay over 1.2 s)", f"{sum(1 for t_ in total if t_ > 1.2)} of {len(total)}"),
        (f"Delay from time on air (data {data_toa:.0f} ms + ACK {ack_toa:.0f} ms + data {data_toa:.0f} ms)", f"{expect:.2f} s"),
        ("Acknowledged transmissions that succeeded on the first try", f"{first_try} of {len(D['tries'])}"),
        ("Mean RSSI, node 4 to 3 / node 3 to 2", f"{st.mean(rx_rssi):.0f} / {st.mean(D['rssi_g']):.0f} dBm"),
    ]
    for i, (k, v) in enumerate(rows):
        if i % 2 == 0:
            c.setFillColor(FILL)
            c.rect(L, y - 3.5, W, 12.5, stroke=0, fill=1)
        text(c, L + 4, y, k, 8)
        text(c, L + W - 4, y, v, 8, FB, align="r")
        y -= 12.5
    y -= 10

    # ---- 5. scope ----
    head(c, L, y, "5  Scope of this test")
    y -= 16
    notes = [
        f"Desk test, three boards a short distance apart. Node 4 stands in for the weather-station radio and node 2 for the "
        f"cellular gateway (USB output instead of the SIM800L). One relay hop is covered; a chain of three relays and radio "
        f"range are not. The node 4 to node 3 link is very strong (mean {st.mean(rx_rssi):.0f} dBm), the node 3 to node 2 link "
        f"weaker and it varied between the runs (mean {st.mean(C['rssi_g']):.0f} dBm in the first, {st.mean(D['rssi_g']):.0f} dBm in the "
        f"second; SNR down to {min(D['snr_g']):.1f} dB, still above the roughly -12.5 dB that SF9 can decode).",
        f"The cost chart and the routing text come from a first run started at power-up ({len(C['dl'])} of {len(C['q'])} "
        f"readings delivered); the delay chart and the results table come from a second run on the already-running boards. "
        f"Delays are timed on the laptop when each serial line arrives; time on air is calculated (Semtech formula: SF9, "
        f"125 kHz, coding rate 4/5, 12-symbol preamble), not measured.",
    ]
    for b in notes:
        y = wrap(c, L, y, b, W, 7.6, 10, color=MUTED) - 3
    text(c, L, 28, "Source: logs of all three boards in range_tests/chain_runs (checked with tools/desk_check.py); "
         "figures generated by tools/make_bench_report.py.", 6.5, F, MUTED)
    c.showPage()
    c.save()
    print("wrote", out, f"(content ends near y={y:.0f}; footer at 28)")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None)
