#!/usr/bin/env python3
"""Decode machdep.x1e_pon_log: the PMIC's own record of resets, faults and power-ons, oldest first.

usage: sysctl -n machdep.x1e_pon_log | python3 tools/pon-log.py

The record has no clock. Every "power-on done" ends one boot, so count back from the last one. Field positions and codes follow the public
descriptions of Qualcomm's SDAM event log; codes without a name here are printed as numbers.
"""
import sys

FIFO_FIRST, FIFO_BYTES, SDAM_BYTES = 0x0B, 0x75, 0x80  # offsets from register 0x40
STATE = {0: "fault", 1: "powering on", 2: "powering off", 3: "on", 4: "reset", 5: "off", 6: "fault", 7: "warm reset"}
RESET_TYPE = {1: "warm reset", 4: "shutdown", 7: "hard reset"}
ON_TRIGGER = {0x84: "PS_HOLD", 0x85: "hard reset", 0x86: "RESIN_N", 0x87: "power key", 0x621: "RTC alarm", 0x640: "sudden power loss recovery"}
OFF_TRIGGER = {
    0x80: "power key held (S2)", 0x81: "RESIN_N held (S2)", 0x82: "power key + RESIN_N held (S2)", 0x83: "PMIC watchdog (S2)",
    0x84: "PS_HOLD dropped by the SoC", 0x85: "software reset", 0x86: "RESIN_N", 0x87: "power key",
}
FAULT1 = ["GP0", "GP1", "GP2", "GP3", "bandgap", "overvoltage", "undervoltage", "AVDD"]
FAULT2 = ["bit0", "bit1", "bit2", "FAULT_N from another PMIC", "fault watchdog", "PBS NACK", "restart PON", "overtemperature stage 3"]
FAULT3 = [f"GP{i}" for i in range(4, 12)]
S3 = ["bit0", "bit1", "bit2", "bit3", "FAULT_N", "fault watchdog", "PBS NACK", "power key / RESIN_N"]
PBL = ["bit0", "bit1", "bit2", "bit3", "bit4", "bit5", "XVDD", "DVDD"]


def bits(value, names):
    return ", ".join(n for i, n in enumerate(names) if value >> i & 1) or "none"


def trigger(code, names):
    return names.get(code) or f"SID{code >> 12} peripheral {code >> 4 & 0xFF:#04x} irq {code & 7}"


def describe(event, hi, lo):
    data = hi << 8 | lo
    if event == 0x01:
        return "power-on trigger: " + trigger(data, ON_TRIGGER)
    if event == 0x06:
        return "reset trigger: " + trigger(data, OFF_TRIGGER)
    if event == 0x07:
        return "reset type: " + RESET_TYPE.get(lo, str(lo))
    if event == 0x08:
        return f"warm resets: {lo}"
    if event == 0x09:
        return f"FAULT: {bits(lo, FAULT1)}; {bits(hi, FAULT2)}" if data else "no fault (1, 2)"
    if event == 0x0A:
        return f"FAULT: {bits(lo, FAULT3)}" if lo else "no fault (3)"
    if event == 0x0C:
        return f"FUNDAMENTAL RESET: supply {bits(hi, PBL)}; stage 3 {bits(lo, S3)}" if data else "no fundamental reset"
    if 0x10 <= event <= 0x1C:
        sid = event - 0x0F
        return f"FAULT in PMIC SID{sid}: {bits(lo, FAULT1)}; {bits(hi, FAULT2)}" if data else f"no fault in SID{sid}"
    if event == 0x20:
        return f"REGULATOR FAULT {data:#06x}" if data else "regulators ready"
    plain = {0x02: "OTP copied", 0x03: "trim loaded", 0x04: "supply check done", 0x05: "PMICs found", 0x0B: "PBS PC at fault",
             0x0D: "power-on sequence starts", 0x0E: "power-on done", 0x0F: "waiting for PS_HOLD"}
    return f"{plain.get(event, f'event {event:#04x}')} ({data:#06x})"


def entries(raw):
    count = raw[5] + 1
    ptr, sdam = raw[6], raw[7]
    if not 1 <= count <= 2 or not 0x4B <= ptr <= 0xBF or sdam >= count:
        raise ValueError(f"unexpected header: count={count} pointer={ptr:#x} block={sdam}")
    ring = b"".join(raw[i * SDAM_BYTES + FIFO_FIRST:i * SDAM_BYTES + FIFO_FIRST + FIFO_BYTES] for i in range(count))
    end = sdam * FIFO_BYTES + ptr - 0x4B
    out = []
    for k in range(len(ring) // 4, 0, -1):
        e = bytes(ring[(end - 4 * k + i) % len(ring)] for i in range(4))
        if any(e):
            out.append(e)
    return out


def main():
    valid, _, text = sys.stdin.read().strip().partition(" ")
    raw = bytes.fromhex(text)
    mask = int(valid.partition("=")[2], 0)
    print(f"valid={mask:#x}")
    if mask & 4:
        print("PON_PBS 0xC0-0xCF:", raw[2 * SDAM_BYTES:].hex(" "))
    if not mask & 1 or (raw[5] and not mask & 2):
        sys.exit("the PMIC log could not be read")
    for state, event, hi, lo in entries(raw):
        print(f"{state:02x} {event:02x} {hi:02x}{lo:02x}  {STATE.get(state, '?'):12} {describe(event, hi, lo)}")


if __name__ == "__main__":
    main()
