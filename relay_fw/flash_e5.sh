#!/bin/bash
# Flash one Wio-E5 / LoRa-E5 mini with an ST-Link V2 (SWD): ./flash_e5.sh <env>   e.g. relay_src | relay | gateway_usb_desk
# Wiring that worked: SWDIO, SWCLK, NRST, GND (3V3 not needed); the board stays powered over its own USB-C.
# What it does on a board with the factory AT firmware (read-out protection RDP 1): removes the protection
# (this MASS-ERASES the AT firmware; it cannot be backed up), writes the firmware, and sets nSWBOOT0=0 so the
# chip always boots from flash (after the RDP change the BOOT0 pin sent it to the ROM bootloader instead).
set -e
ENV=${1:?usage: flash_e5.sh <env>}
cd "$(dirname "$0")"
export PATH=$PATH:$HOME/Library/Python/3.9/bin
pio run -e "$ENV" >/dev/null
BIN=.pio/build/$ENV/firmware.bin
OCD=(openocd -f interface/stlink.cfg -c "adapter speed 1800" -f target/stm32wlx.cfg
     -c "reset_config srst_only srst_nogate connect_assert_srst")
# 1. remove read-out protection if set (mass erase)
if "${OCD[@]}" -c "init; reset halt; flash probe 0; exit" 2>&1 | grep -q "RDP level 1"; then
  "${OCD[@]}" -c "init; reset halt; stm32l4x unlock 0; stm32l4x option_load 0; exit" >/dev/null 2>&1 || true
  sleep 2
fi
# 2. write + verify (the default flash algorithm only works at 1800 kHz here)
"${OCD[@]}" -c "init; reset halt; program $BIN 0x08000000 verify; exit" 2>&1 | grep -E "Verified OK|Error" || true
# 3. boot from flash regardless of the BOOT0 pin
"${OCD[@]}" -c "init; reset halt; stm32l4x option_write 0 0x20 0x3BFFF0AA 0xFFFFFFFF; stm32l4x option_load 0; exit" >/dev/null 2>&1 || true
sleep 2
"${OCD[@]}" -c "init; reset run; exit" >/dev/null 2>&1
echo "flashed $ENV"
