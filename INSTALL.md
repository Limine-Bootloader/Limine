# Build and Install Instructions

> **NOTE:** This document is about building and installing Limine.
> For information about deployment for usage, see [USAGE.md](USAGE.md).

## Prerequisites

In order to build Limine, the following programs have to be installed:
common UNIX tools (also known as `coreutils`),
`GNU make`, `grep`, `sed`, `find`, `awk`, `nasm` (necessary to build the x86
ports), `mtools` (optional, necessary to build `limine-uefi-cd.bin`).
Furthermore, `gcc` or `llvm/clang` must also be installed, alongside
the respective binutils.

## Configure

If using a release tarball (recommended, see
https://github.com/Limine-Bootloader/Limine/releases), run `./configure`
directly.

If checking out from the repository, run `./bootstrap` first in order to
download the necessary [dependencies](3RDPARTY.md) and generate the configure
script (`git`, `patch`, `GNU autoconf` 2.64 or later and `GNU automake` 1.13
or later required).

`./configure` takes arguments and environment variables; for more information
on these, run `./configure --help`.

> **NOTE:** `./configure` by default does not build any Limine port. Make sure
> to read the output of `./configure --help` and enable any or all ports!

Limine supports both in-tree and out-of-tree builds. Simply run the `configure`
script from the directory you wish to execute the build in. The following
`make` commands are supposed to be run inside the build directory.

## Building

To build Limine, run:
```bash
make    # (or gmake where applicable)
```

## Checks

Limine comes with checks that boot it under QEMU on each port the build
enabled. QEMU runs without a window, so the checks run headless, from a text
terminal or over SSH, and they need no root privileges.

### Check prerequisites

The checks need a tree configured with `--enable-tests`, which `--enable-all`
does not turn on. Besides what building Limine needs, `configure` then looks
for what every run of the checks needs, and stops where it is missing:
- Python 3.8 or later, as `python3`, or else `python`, or the command that
  `PYTHON` names when given to `configure`;
- `mtools`, which makes the disk images;
- QEMU 9.2 or later, for the ports that are enabled: `qemu-system-x86_64` for
  the BIOS, IA-32 UEFI, and x86-64 UEFI ports, and `qemu-system-aarch64`,
  `qemu-system-riscv64`, and `qemu-system-loongarch64` for the other UEFI
  ports. Before 10.0, the TPM checks skip loongarch64.

The checks that need one of these are skipped where it is missing:
- `xorriso`, which makes the CD images;
- `swtpm`, for the TPM checks;
- `openssl`, for the Secure Boot keys and signatures;
- `b3sum`, for the BLAKE3 hash checks;
- `git`, for the checks of the scripts that check commits and code style.

`make check` also runs:
- `curl`, `gunzip`, `tar`, and one of `sha256sum`, `sha256`, and `shasum`, to
  fetch the UEFI firmware, unless `--ovmfdir` gives it;
- `ps`, to find the `-j` option it was run with, where GNU make is older than
  4.2;
- for coverage reports, `clang`, `llvm-objdump`, `llvm-symbolizer`,
  `llvm-profdata`, and `llvm-cov`.

The kernels and other programs the checks boot are built with the toolchain
that builds Limine, which `configure` tests with them too, and the flags given
for it, such as `CFLAGS_FOR_TARGET`. Checks of what that toolchain has no
support for, such as packed relative relocations, are skipped.

### Running the checks

To run the checks, run:
```bash
make check    # (or gmake where applicable)
```

This builds Limine and the programs the checks boot, and runs every check on
every port the build enabled, as many at a time as `make`'s `-j` option asks
for, as in `make check -j8`, or one at a time without it. A `-j` that gives no
number has half as many run as there are processors, up to 8. Checks that boot
a CD or PXE image the build was not configured to make are skipped. The UEFI
ports boot the firmware from https://github.com/osdev0/edk2-ovmf-stable-bins,
which `make check` downloads into the `edk2-ovmf-bins` directory when it is to
run checks on one of them, unless the release that Limine uses is there already
or `--ovmfdir` gives other firmware.

A line is printed for each check as it finishes. The results go to the
`checks-results` directory: a directory for each check and port, with its
logs, screenshots, and, if it failed, its disk images, and a `results.json`
file summing up the whole run.

Options for the check runner, which only runs through `make check`, go in
`CHECKFLAGS`, as in `make check CHECKFLAGS='-p bios -t menu'`:
- `-k PATTERN`: only run the checks whose name matches the glob `PATTERN`, or
  contains it.
- `-p PORT`: only run checks on `PORT`, one of `bios`, `uefi-ia32`,
  `uefi-x86-64`, `uefi-aarch64`, `uefi-riscv64`, and `uefi-loongarch64`.
- `-t TAG`: only run the checks tagged `TAG`, such as `menu`, `linux`, or
  `tpm`.
- `-j JOBS`: run `JOBS` checks at a time, whatever `make`'s own `-j` says.
- `--list`: list the checks that would run instead of running them.
- `--keep`: keep the disk images of the checks that passed too.
- `--outdir DIR`: put the results in `DIR`.
- `--ovmfdir DIR`: take the UEFI firmware from `DIR`.
- `--coverage`: record which lines of Limine and of the `limine` host tool the
  checks run, and report it in the `coverage` directory among the results.

`-k`, `-p`, and `-t` can each be given more than once, and a check runs on a
port when it matches one of the values given for each of them. A value that no
check matches on any port is an error. `make check CHECKFLAGS=--help` lists
every option. On a slow machine, setting the `LIMINE_CHECK_SLOWDOWN`
environment variable to a number multiplies every timeout by it.

To remove the check programs and results, run:
```bash
make check-clean    # (or gmake where applicable)
```

`make clean` removes them as well.

## Installing

This step will install Limine files to `share` and `bin` directories in the
specified prefix (default is `/usr/local`, see `./configure --help`).

To install Limine, run:
```bash
make install    # (or gmake where applicable)
```
