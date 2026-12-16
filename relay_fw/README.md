# LakeLink firmware for the Wio-E5 / LoRa-E5 mini (STM32WLE5JC)

Runs relays and the one gateway directly on the radio board: no computer, no ESP32, no AT firmware.
Same hop protocol and automatic routing as the ESP32 nodes (`../src/hop_node`, `../lib/hoplink`); stations are
ESP32 + LoRa radio.

| Env | Role |
|---|---|
| `relay` | ROLE 2: acknowledges and forwards readings towards the gateway (set a unique `NODE_ID` per relay) |
| `gateway` | ROLE 3: the sink; checks signatures, drops repeats, uploads through a SIM800L to `CELL_URL` |
| `gateway_usb` | ROLE 3 without the modem: prints `DELIVERED {json}` lines on USB (bench tests) |

Build: `pio run -e <env>`. Host tests: `../tools/run_tests.sh` (frames, routing simulation, upload queue) and
test/host (RFC 4231 HMAC vectors + parity with hopnet.py).
Flash (ERASES the factory AT firmware for good): ST-Link V2 on SWDIO, SWCLK, RST, GND, 3V3, board USB-C unplugged.

Gateway wiring: SIM800L TXD -> RX2 (PA3), SIM800L RXD <- TX2 (PA2) through a divider (the modem's inputs take
2.8 V), VBAT straight from the 18650 cell with a large capacitor (2 A bursts), common GND. The modem is driven
from `loop()`; while it waits (a 2G upload can take a minute) the radio keeps receiving, acknowledging and
beaconing, so the network never stops.

## Status
| Item | State |
|---|---|
| Crypto + link frames | done, host-tested (RFC 4231, byte parity with Python) |
| Automatic next hop (BEACON/SOLICIT, lib/hoplink/route.h) | done, simulation-tested; **not yet run on hardware** |
| Relay and gateway logic (ack, repeats, queue, retries/backoff, end-to-end repeats) | written, compiles, **not yet run on hardware** |
| SIM800L uplink on the second UART (shared with the ESP32 gateway, lib/cellmodem) | compiles, **not yet run on hardware** |
| Gateway boot counter in flash (orders routing epochs across restarts) | done; written after 1 min of uptime |
| Duty-cycle limiter per EU868 sub-band (incl. acknowledgements and beacons) | done (RAM only) |
| Watchdog (8 s) | done |
| **Antenna switch mode for the Wio-E5-LE (LP vs HP path)** | **UNVERIFIED** - `RFSW_USE_LP` build flag; confirm before full power |
| Queue persistence in flash (custody across power loss) | **not yet** - power loss loses queued packets |
| Sleep between packets | not yet - listens continuously (~6-7 mA) |
| Which UART `Serial` uses on this board (variant: USART1, PB6/PB7) | to confirm on hardware (log output) |
