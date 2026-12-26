# ThinkPad X9-15 Gen 1 — PL1 throttling after s2idle

This project packages the experimental `lnl_pl1_resume_fix` kernel module for
Arch Linux. On a ThinkPad X9-15 with an Intel Core Ultra 7 258V, all CPU cores
sometimes stayed at 400 MHz after several hours of sleep. On resume, the module
briefly shortens the MMIO and MSR averaging windows for the long-term power
limit (PL1), then restores both windows. The power limits in watts stay unchanged.

Shawn Nematbakhsh developed the [original kernel workaround and published the measurements](https://github.com/snematbakhsh/lunar-lake-s2idle-pl1).
This repository adds Arch Linux packaging, DKMS integration, automatic loading
at boot, and tools for recording a resume on the X9-15.

## Is this workaround relevant to your laptop?

This package was tested on a ThinkPad X9-15 Gen 1 with an Intel Core Ultra 7
258V running Arch Linux. The module targets Intel Lunar Lake processors.
The diagnostic script assumes eight cores and samples MSRs on CPUs 0 and 4.

If the desktop feels slow after a long sleep, [record a resume](#record-one-resume)
before installing the module. Look for several consecutive samples with all
eight cores near 400,000 kHz and `PL1` in both `cpu0_active` and `cpu4_active`.
A single low frequency reading while the CPU is idle is inconclusive.

## What changes on your system

**At installation**, pacman places the module source, its Makefile, and
`dkms.conf` in `/usr/src/lnl_pl1_resume_fix-<version>/`. DKMS builds the
module for kernels with matching headers and installs it under
`/usr/lib/modules/<kernel>/updates/dkms/`. The package also creates
`/usr/lib/modules-load.d/lnl_pl1_resume_fix.conf` so systemd loads the
module at boot. It leaves existing sleep hooks untouched.

**On each resume from s2idle**, the module accesses CPU registers directly.
With the default settings, it waits for the memory-mapped (MMIO) interface
to become available and checks both that interface and the model-specific
register (MSR). For each enabled, accessible, unlocked PL1 limit, it saves
the current averaging window and selects the shortest window
(`pulse_raw=0`, about 1 ms on the tested X9-15).

The module keeps the short window in effect for 250 ms (`hold_ms=250`),
then restores the saved window bits. At the end of resume it checks them
again and retries restoration if they differ.
The module leaves the PL1 and PL2 wattage settings and the platform power
profile unchanged.

## File origins and credits

The two upstream files below are unmodified copies from commit
[`51d091a`](https://github.com/snematbakhsh/lunar-lake-s2idle-pl1/tree/51d091abb00f622a3b79b6d57e12f9ea7db852dd/kmod).
The build uses the local copies and verifies their SHA-256 checksums against
the values in `PKGBUILD`. Updating the kernel triggers a DKMS rebuild from
the installed sources. It does not fetch a newer upstream revision.

| File in this repository | Origin and purpose |
| --- | --- |
| [x9-shawn/lnl_pl1_resume_fix.c](x9-shawn/lnl_pl1_resume_fix.c) | [Upstream module source](https://github.com/snematbakhsh/lunar-lake-s2idle-pl1/blob/51d091abb00f622a3b79b6d57e12f9ea7db852dd/kmod/lnl_pl1_resume_fix.c) implementing the resume workaround. |
| [x9-shawn/Makefile](x9-shawn/Makefile) | [Upstream module Makefile](https://github.com/snematbakhsh/lunar-lake-s2idle-pl1/blob/51d091abb00f622a3b79b6d57e12f9ea7db852dd/kmod/Makefile) for building the out-of-tree module. |
| [x9-shawn/COPYING](x9-shawn/COPYING) | Module license text, copied from the Arch Linux SPDX file `/usr/share/licenses/spdx/GPL-2.0-only.txt`. |
| [Makefile](Makefile) | Project build commands for checking the sources and creating the Arch package. |
| [x9-shawn/PKGBUILD](x9-shawn/PKGBUILD) and [x9-shawn/dkms.conf](x9-shawn/dkms.conf) | Local packaging, automatic rebuilds, and boot configuration. |
| [check-x9.sh](check-x9.sh) and [x9_resume.py](x9_resume.py) | Local recording tools. The CPU limit labels follow the [Linux turbostat decoder](https://github.com/torvalds/linux/blob/master/tools/power/x86/turbostat/turbostat.c). |
| [99-x9-pl1](99-x9-pl1) | Legacy X9-15 hook inspired by the [Galaxy Book5 PL1 workaround](https://github.com/Andycodeman/samsung-galaxy-book-linux-fixes/tree/main/resume-pl1-fix). It changes only the MMIO window and is excluded from the DKMS package. |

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

Check that DKMS reports `installed` for the target kernel. Installing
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
