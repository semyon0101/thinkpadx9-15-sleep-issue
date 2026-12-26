# ThinkPad X9-15 Gen 1 — PL1 throttling after s2idle

This project packages the experimental `lnl_pl1_resume_fix` kernel module for
Arch Linux. On a ThinkPad X9-15 with an Intel Core Ultra 7 258V, all CPU cores
sometimes stayed at 400 MHz after several hours of sleep. On resume, the module
briefly shortens the MMIO and MSR averaging windows for the long-term power
limit (PL1), then restores both windows. The power limits in watts stay unchanged.

The module source and Makefile in [x9-shawn](x9-shawn/) are unmodified copies
from [Shawn Nematbakhsh's repository](https://github.com/snematbakhsh/lunar-lake-s2idle-pl1/tree/51d091abb00f622a3b79b6d57e12f9ea7db852dd/kmod).
The module is licensed under [GPL-2.0-only](x9-shawn/COPYING).
This out-of-tree module accesses CPU registers directly.

## Is this workaround relevant to your laptop?

This package was tested on a ThinkPad X9-15 Gen 1 with an Intel Core Ultra 7
258V running Arch Linux. The module targets Intel Lunar Lake processors.
The diagnostic script assumes eight cores and samples MSRs on CPUs 0 and 4.

If the desktop feels slow after a long sleep, [record a resume](#record-one-resume)
before installing the module. Look for several consecutive samples with all
eight cores near 400,000 kHz and `PL1` in both `cpu0_active` and `cpu4_active`.
A single low frequency reading while the CPU is idle is inconclusive.

## Build

On Arch Linux x86_64 with the standard `linux` kernel, install `base-devel`,
`dkms`, `linux-headers`, and `python`. Use a project path without spaces
and run these commands from the project root as a regular user.

```bash
make check
make
```

`make check` checks script syntax and source checksums, then compiles the module
for the running kernel in `.build/module/`. To test another installed kernel,
run `make check KERNEL=7.3.9-arch1-1`, replacing the example version with the
directory name under `/usr/lib/modules/`. Install the matching headers first.

`make` builds the DKMS source package in `dist/` and prints its path. Rebuilding
replaces the package of the same version. The project includes all module sources.
Neither command installs or loads the module or suspends the machine.

## Install and verify

If the legacy hook at `/usr/lib/systemd/system-sleep/99-x9-pl1` exists, make
sure it is not executable. Running both workarounds can cause conflicting writes
to the same PL1 window. Use the exact package path printed by the build.

```bash
sudo pacman -U ./dist/lnl-pl1-resume-fix-dkms-0.1.g51d091a-1-x86_64.pkg.tar.zst
dkms status -m lnl_pl1_resume_fix
modinfo -n lnl_pl1_resume_fix
```

Check that DKMS reports `installed` for the target kernel. At boot, systemd reads
`/usr/lib/modules-load.d/lnl_pl1_resume_fix.conf` to load the module. Installing
the package leaves any manually loaded instance in memory. After rebooting
and completing one suspend/resume cycle, check the kernel log and module counters.

```bash
journalctl -k -b -g lnl_pl1_resume_fix
grep . /sys/module/lnl_pl1_resume_fix/parameters/{pulses,fixups,last_mmio_delay_us}
```

Pacman runs DKMS after kernel updates. Check the DKMS status for the new kernel
before rebooting. Kernel API changes may require updated module sources.

To remove the package, run `sudo pacman -R lnl-pl1-resume-fix-dkms`. A loaded
module stays in memory until you unload it or reboot.

## Record one resume

Run `bash check-x9.sh` before suspending and leave the terminal open. The
script uses `sudo` to read model-specific registers (MSRs). After at least
five seconds of sleep, it records the first minute of samples after resume
in a CSV file and saves the corresponding journal entries alongside it.

The default recording leaves power settings unchanged. To check access before
a long sleep, run `sudo python3 -I x9_resume.py --check`. If MSRs are unavailable,
check whether the `msr` kernel module is loaded. The optional `--test-pl1` mode
writes to the MMIO window. Avoid it while the kernel module or legacy hook is active.

Review the log for hostnames and other identifying details before sharing it.
Git ignores `resume*.csv` and `resume*.log`. The package excludes the legacy
`99-x9-pl1` hook and the diagnostic scripts.

## Update the module sources

1. Review the upstream changes and update the commit links in
   `x9-shawn/PKGBUILD` and this README.
2. Keep `pkgver` in `PKGBUILD` in sync with `PACKAGE_VERSION` in `dkms.conf`.
   Reset `pkgrel` to 1 for a new version. For packaging-only changes, increment
   `pkgrel`.
3. After reviewing the files, run
   `sha256sum x9-shawn/{lnl_pl1_resume_fix.c,Makefile,dkms.conf}` and update
   `sha256sums` in `PKGBUILD` in the same order.
4. Repeat the build and inspect the resulting package with `pacman -Qlp`
   followed by the package path.
