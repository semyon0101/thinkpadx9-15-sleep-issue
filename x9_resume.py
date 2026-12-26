"""Record one ThinkPad X9-15 resume and write CSV to standard output."""
import argparse
import csv
import signal
import os
from pathlib import Path
import sys
import time

SYS = Path("/sys")
CPU = SYS / "devices/system/cpu"
RAPL = SYS / "class/powercap"
CPUS = sorted(CPU.glob("cpu[0-9]*/cpufreq"))
REASONS = {0: "PROCHOT", 1: "thermal", 6: "VR_thermal", 8: "current",
           9: "core_power", 10: "PL1", 11: "PL2", 15: "bit15"}


def read(path):
    try:
        return path.read_text().strip()
    except OSError:
        return "NA"


def msr(cpu, reg):
    try:
        with open(f"/dev/cpu/{cpu}/msr", "rb", buffering=0) as device:
            return int.from_bytes(os.pread(device.fileno(), 8, reg), "little")
    except OSError:
        return None


def decode(value):
    if value is None:
        return "NA"
    return "|".join(name for bit, name in REASONS.items() if value & (1 << bit)) or "-"


def sample():
    row = {}
    for cpu in (0, 4):  # P and E cores on this machine
        limit = msr(cpu, 0x64F)
        thermal = msr(cpu, 0x19C)
        row[f"cpu{cpu}_64f"] = hex(limit) if limit is not None else "NA"
        row[f"cpu{cpu}_active"] = decode(limit)
        row[f"cpu{cpu}_19c"] = hex(thermal) if thermal is not None else "NA"
        row[f"cpu{cpu}_power_limit"] = (thermal >> 10) & 1 if thermal is not None else "NA"
    for policy in CPUS:
        row[policy.parent.name + "_kHz"] = read(policy / "scaling_cur_freq")
    row["max0_kHz"] = read(CPUS[0] / "scaling_max_freq")
    row["epp"] = read(CPUS[0] / "energy_performance_preference")
    row["profile"] = read(SYS / "firmware/acpi/platform_profile")
    row["ac"] = read(SYS / "class/power_supply/AC/online")
    row["pkg_uJ"] = read(RAPL / "intel-rapl:0/energy_uj")
    for kind in ("intel-rapl", "intel-rapl-mmio"):
        for i in (0, 1):
            row[f"{kind}_PL{i+1}_uW"] = read(RAPL / f"{kind}:0/constraint_{i}_power_limit_uw")
    for zone in ZONES:
        row[zone.name + "_" + read(zone / "type") + "_mC"] = read(zone / "temp")
    return row


ZONES = [z for z in SYS.glob("class/thermal/thermal_zone*") if read(z / "type") == "x86_pkg_temp"]


def sleep_seconds():
    return time.clock_gettime(time.CLOCK_BOOTTIME) - time.monotonic()


MMIO = RAPL / "intel-rapl-mmio:0"
WINDOW = MMIO / "constraint_0_time_window_us"
MODEL = SYS / "class/dmi/id/product_version"
EXTRA = {
    "microcode": CPU / "cpu0/microcode/version",
    "bios": SYS / "class/dmi/id/bios_version",
    "battery_pct": SYS / "class/power_supply/BAT0/capacity",
    "hw_sleep_us": SYS / "power/suspend_stats/last_hw_sleep",
    "floor_status": SYS / "bus/pci/devices/0000:00:04.0/power_limits/power_floor_status",
    "pkg_throttle_ms": CPU / "cpu0/thermal_throttle/package_throttle_total_time_ms",
}
for gt in SYS.glob("class/drm/card[0-9]*/device/tile*/gt*/freq0/throttle/reasons"):
    EXTRA["_".join(gt.parts[-6:-3]) + "_gpu_reasons"] = gt
for domain in sorted(RAPL.glob("intel-rapl*:*")):
    for pattern in ("name", "enabled", "constraint_*_time_window_us",
                    "constraint_*_power_limit_uw", "max_energy_range_uj"):
        for path in domain.glob(pattern):
            EXTRA[domain.name + "_" + path.name] = path

TAU = MMIO.name + "_" + WINDOW.name


def snapshot():
    row = {"unix_ms": time.time_ns() // 1_000_000, **sample()}
    for reg in (0x606, 0x610, 0x613, 0x65C, 0x64D, 0x1B1, 0x774):
        value = msr(0, reg)
        row[f"msr_{reg:x}"] = "NA" if value is None else hex(value)
    row.update({name: read(path) for name, path in EXTRA.items()})
    return row


def limited(row):
    return (len(CPUS) == 8 and
            all("PL1" in row[f"cpu{i}_active"].split("|") for i in (0, 4)) and
            all(row[p.parent.name + "_kHz"].isdigit() and
                0 < int(row[p.parent.name + "_kHz"]) <= 420000 for p in CPUS))


def eligible(saved):
    return (read(MODEL) == "ThinkPad X9-15 Gen 1" and
            read(MMIO / "name") == "package-0" and
            read(MMIO / "constraint_0_name") == "long_term" and
            read(MMIO / "enabled") == "1" and
            saved.isdigit() and int(saved) > 1000000 and read(WINDOW) == saved)


def pulse(saved, record):
    # Defer terminal interruptions until the original time window is verified.
    if not eligible(saved):
        print("Skipping the test because the MMIO settings changed.", file=sys.stderr)
        return
    mask = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT, signal.SIGHUP, signal.SIGTERM})
    try:
        try:
            WINDOW.write_text("125000\n")
            actual = read(WINDOW)
            if not actual.isdigit() or not 120000 <= int(actual) <= 130000:
                raise ValueError(f"Unexpected PL1 window of {actual} us")
            end = time.monotonic() + 5
            while time.monotonic() < end:
                record("pulse")
                time.sleep(0.25)
        except (OSError, ValueError) as exc:
            print(f"PL1 test failed — {exc}", file=sys.stderr)
        finally:
            for _ in range(3):
                if read(WINDOW) == saved:
                    break
                try:
                    WINDOW.write_text(saved + "\n")
                except OSError:
                    time.sleep(0.05)
            if read(WINDOW) != saved:
                raise RuntimeError(f"Failed to restore {saved} us in {WINDOW}. Reboot the laptop.")
            print(f"Verified the original PL1 window of {saved} us.", file=sys.stderr)
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)
    record("restored")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="print one read-only snapshot and exit")
    mode.add_argument("--test-pl1", action="store_true", help="shorten the MMIO PL1 window for 5 seconds after 10 seconds of continuous throttling")
    args = parser.parse_args()
    before = snapshot()
    saved = before.get(TAU, "NA")
    if any(before[f"cpu{i}_{reg}"] == "NA" for i in (0, 4) for reg in ("19c", "64f")):
        print("Cannot read MSRs. Check permissions and confirm that the msr module is loaded.", file=sys.stderr)
        if not args.check:
            return 1
    test = args.test_pl1 and eligible(saved) and os.access(WINDOW, os.W_OK)
    if args.test_pl1 and not test:
        print("MMIO test unavailable. Recording only.", file=sys.stderr)
    writer = csv.DictWriter(sys.stdout, ["phase", "seconds", "sleep_s", *before], lineterminator="\n")
    writer.writeheader()
    writer.writerow(dict(phase="before", seconds=0, sleep_s=0, **before))
    sys.stdout.flush()
    if args.check:
        return 0
    print(f"PL1 window {saved} us. MMIO test {'enabled' if test else 'disabled'}. Waiting for suspend.", file=sys.stderr)
    initial = sleep_seconds()
    while (duration := sleep_seconds() - initial) < 5:
        time.sleep(0.25)
    start = time.monotonic()
    print(f"Resumed after {duration:.0f} seconds of sleep. Recording for 60 seconds.", file=sys.stderr)

    recovery = None
    intervention = None

    def record(phase):
        nonlocal recovery, intervention
        elapsed = time.monotonic() - start
        row = snapshot()
        if phase == "pulse" and intervention is None:
            intervention = elapsed
        if count and recovery is None and all(
            row[f"cpu{i}_active"] != "NA" and "PL1" not in row[f"cpu{i}_active"]
            for i in (0, 4)
        ) and any(row[p.parent.name + "_kHz"].isdigit() and
                  int(row[p.parent.name + "_kHz"]) > 500000 for p in CPUS):
            recovery = elapsed
        writer.writerow(dict(phase=phase, seconds=round(elapsed, 3), sleep_s=round(duration, 2), **row))
        sys.stdout.flush()
        return row

    blocked_since = None
    previous = None
    longest = 0.0
    count = 0
    while (elapsed := time.monotonic() - start) < 60:
        row = record("resume")
        blocked = limited(row)
        count += int(blocked)
        # A sampling gap cannot establish sustained throttling.
        if not blocked:
            blocked_since = None
        elif blocked_since is None or elapsed - previous > 1:
            blocked_since = elapsed
        previous = elapsed
        continuous = elapsed - blocked_since if blocked_since is not None else 0.0
        if intervention is None:
            longest = max(longest, continuous)
        if test and continuous >= 10 and elapsed <= 15:
            test = False
            print(f"PL1 throttling persisted for {continuous:.2f} seconds. Testing a shorter window.", file=sys.stderr)
            pulse(saved, record)
        if not args.test_pl1 and elapsed < 8:
            time.sleep(0.05)
        else:
            time.sleep(0.25 if elapsed < 15 else 0.5)
    print(f"Recorded {count} samples outside the test pulse with PL1 active and all cores at or below 420 MHz.", file=sys.stderr)
    if count:
        print(f"Longest continuous throttling observed before the test or end of recording — {longest:.2f} s.", file=sys.stderr)
    if recovery is not None:
        print(f"First sample above 500 MHz with PL1 clear at {recovery:.2f} seconds after recording started.", file=sys.stderr)
        if intervention is not None and recovery >= intervention:
            print(f"Recovery occurred {recovery - intervention:.2f} seconds after the test pulse began.", file=sys.stderr)
    elif count:
        print("The trace did not confirm recovery.", file=sys.stderr)
    else:
        print("No sustained 400 MHz PL1 limit was detected in the recorded samples.", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
