# Usage

> **NOTE:** The Limine files referred to here are those contained inside
> ${PREFIX}/share/, installed there as a product of the steps described in
> [INSTALL.md](INSTALL.md).

## UEFI
The `BOOT*.EFI` files are valid EFI applications that can be simply copied to
the `/EFI/BOOT` directory of a FAT formatted EFI system partition. These files
can be installed there and coexist with a BIOS installation of Limine
(see below) so that the disk will be bootable on both BIOS and UEFI systems.

A valid config file should also be provided as described in
[CONFIG.md](CONFIG.md).

If the root directory of the volume Limine was loaded from contains a UEFI
Shell executable, the menu offers a `U` key ("UEFI Shell") that chainloads
it. The file name depends on the Limine EFI executable:

* `shellx64.efi` for `BOOTX64.EFI`
* `shellia32.efi` for `BOOTIA32.EFI`
* `shellaa64.efi` for `BOOTAA64.EFI`
* `shellriscv64.efi` for `BOOTRISCV64.EFI`
* `shellloongarch64.efi` for `BOOTLOONGARCH64.EFI`

This is not available when Limine is booted over PXE.

## Secure Boot
Sign the Limine EFI executable with a key trusted by the firmware. To protect
the configuration too, use `limine enroll-config` **before** signing. Use
a 64-byte BLAKE2b digest or a 128-byte BLAKE3 digest
(`b3sum --length 128 limine.conf` for BLAKE3). Limine checks an enrolled
checksum on every boot.

Secure Boot applies in User Mode and Deployed Mode when `SecureBoot` is 1 and
`SetupMode` is 0 or absent. A missing or clear `SecureBoot`, or a set
`SetupMode`, disables enforcement. Limine halts if it cannot determine
whether Secure Boot is active.

With Secure Boot active, the editor and UEFI Shell shortcut are disabled.
Limine halts if it cannot match the boot device or find a configuration. It
reads files itself, including on ISO 9660 and over PXE. The [configuration
search order](CONFIG.md#location-of-the-config-file) still applies.

**With an enrolled checksum**, native Linux, Limine, and supported Multiboot
entries require hashes on the kernel, modules, initramfs files, and external
device trees. An unsigned Linux kernel with a matching hash can boot. For a
`$` path, Limine checks the compressed bytes before decoding. It skips
unverified wallpapers and fonts.

**Without an enrolled checksum**, `protocol: linux` requires a kernel the
firmware accepts as an EFI image. Limine passes the kernel bytes and full
device path to `LoadImage`, unloads the image, and boots the same bytes with
the native Linux loader. A verification or unload error stops the boot.
Limine rejects external device trees, compressed `$` paths, and other native
protocols. It ignores custom fonts and wallpapers. The configuration, command
line, and external initramfs are outside the kernel signature. Measuring these
inputs does not authenticate them.

In both cases, use `protocol: efi` for an EFI application or Unified Kernel
Image (UKI). Limine calls `LoadImage` with the full device path and file
bytes, then `StartImage`. A path hash cannot replace firmware approval. A
compressed EFI image also requires a hash on the compressed file. The
`efi_boot_entry` protocol requests a firmware boot entry on the next boot.

## Measured Boot

Limine measures when UEFI Secure Boot is active or `measured_boot: yes` is
set, provided the firmware exposes a TPM through TCG2, or, on confidential
computing platforms without one, `EFI_CC_MEASUREMENT_PROTOCOL`. With Secure
Boot active, the lack of both produces a warning. An old interface, missing
bank information, no reported active SHA-2 bank, or no TCG 2.0 log also
produces a warning, and Limine continues measuring if it can. A failed
measurement halts the boot under Secure Boot. If the event log fills up, the
PCR still changes. Limine warns once and does not repeat the measurement.

Firmware can record the device paths of Limine and images passed to
`LoadImage` in PCR 4 events and the signing authorities in PCR 7. The
firmware decides which events it emits. For EFI entries Limine measures the
configuration and leaves any further measurements to the firmware and child.
For native Linux it measures each external initramfs itself.

The native measurements follow the GRUB convention from the
[UAPI Linux TPM PCR Registry](https://uapi-group.org/specifications/specs/linux_tpm_pcr_registry/):

* **PCR 8** receives, in order, the kernel command line of the booted entry
  (from its `cmdline` config option, exactly as Limine will hand it to the
  kernel), the kernel image's path, each module/initrd's path in the order
  they appear in the config, and the DTB's path when the booted protocol
  consumes one specified via `dtb_path` or `global_dtb`. Any trailing
  `#<hash>` integrity suffix is stripped before measurement so PCR 8 stays
  stable across kernel/module/DTB updates; the `$` decompression prefix is
  preserved as part of the policy.
* **PCR 9** receives, in order, the on-disk `limine.conf` bytes (before any
  in-memory cleanup), the kernel image as read from disk, each module/initrd
  in the order they appear in the config, and, when the booted protocol
  consumes a device tree blob, the DTB as loaded (taken from
  `dtb_path`/`global_dtb` if set, otherwise from the firmware's
  `EFI_DTB_TABLE_GUID` table) before Limine's `/chosen` and memory-node
  fixups.

The Limine boot protocol consumes a device tree whether or not the executable
asks for it, as Limine keeps off the memory that the tree reserves.

Limine uses event type `EV_IPL` (`0x0000000d`). Each event's payload
in the TCG log is the NUL-terminated description identifying what was
measured: `cmdline: <cmdline>` for command lines, `path: <kernel_path>` for
the kernel image, `module_path: <module_path>` for modules and initrds,
`dtb_path: <dtb_path>` for a DTB loaded from a file, `efi_dtb` for the
firmware-provided DTB, and `limine_cfg` for the configuration.

With `EFI_CC_MEASUREMENT_PROTOCOL`, the event log holds the index of the
measurement register that `MapPcrToMrIndex` gives for a PCR in place of the
PCR's (e.g. on Intel TDX, 3, for RTMR[2], for both PCR 8 and PCR 9). The rest
of this section applies unchanged.

The captured TCG event log is published to the operating system via the
`LINUX_EFI_TPM_EVENT_LOG` configuration table (for the Linux protocol), or
via the TPM Event Log feature (for the Limine boot protocol). The latter
does not pass on a log that the firmware truncated for lack of room.

The following additional behaviours also apply, so that the PCR state at
handoff is consistent across attempts:

* Any panic halts the system unconditionally; there is no return to the menu,
  so a partially-extended PCR chain cannot be re-extended on a second attempt.
* On the IA-32 UEFI port, modules **must** fit below 4 GiB. Firmware's
  `HashLogExtendEvent` cannot reach addresses above 4 GiB on a 32-bit
  firmware, so an above-4-GiB allocation would result in an unmeasured module.

### Reproducing the digests
For an external verifier to recompute a PCR extend, hash exactly these bytes:

For PCR 8:

* `cmdline: <cmdline>`: the kernel command line bytes, without trailing
  NUL, i.e. `strlen(cmdline)` bytes.
* `path: <kernel_path>`: the kernel image's path string with any trailing
  `#<hash>` suffix stripped, without trailing NUL.
* `module_path: <module_path>`: the module/initrd's path string with any
  trailing `#<hash>` suffix stripped, without trailing NUL.
* `dtb_path: <dtb_path>`: the DTB file's path string with any trailing
  `#<hash>` suffix stripped, without trailing NUL.

For PCR 9:

* `limine_cfg`: the configuration bytes verbatim (no trailing newline added,
  no NUL appended).
* `path: <kernel_path>`: the full file bytes of the kernel image as opened
  by Limine (post-decompression for `$`-prefixed paths, after hash
  verification where a hash is supplied).
* `module_path: <module_path>`: the full file bytes of the module/initrd as
  loaded, without alignment padding.
* `dtb_path: <dtb_path>`/`efi_dtb`: the device tree blob bytes as loaded,
  before Limine's `/chosen` and memory-node fixups (i.e. exactly the bytes
  on disk or in the firmware's `EFI_DTB_TABLE_GUID` table).

## Confidential computing guests

Limine boots in AMD SEV, SEV-ES, and SEV-SNP guests and Intel TDX trust domains
(TDs) on x86-64, and in Arm CCA Realms on aarch64, all with UEFI firmware.

What they can boot differs from other machines:

* `protocol: linux` and EFI chainloading work in all of them. In SEV-ES and
  SEV-SNP guests and TDs, a Linux kernel needs a 64-bit entry point.
* `protocol: limine` and Multiboot 1 and 2 are refused in all of them.

Linux kernels that can accept memory are left what the firmware has not
accepted. For others, Limine has all of it accepted, which takes time in large
guests.

### Guests under a paravisor
SEV-SNP guests and TDs can run under a paravisor, as Azure's confidential VMs
do, which has them look much like ordinary machines. The same protocols are
refused there where the paravisor says that it is there, as Hyper-V's does by
CPUID leaf 0x4000000C. One that hides itself leaves an ordinary machine.
Nothing else in this section applies but this: `EFER.NXE` is set in a TD, at
32-bit entry points too, and must not be cleared, and `EFER.SVME` stays set in
an SEV-SNP guest.

### Limits
* In an SEV-SNP guest outside of VMPL 0, Limine accepts memory through a Secure
  VM Service Module (SVSM). Without one, memory that it would have to accept
  stays reserved. An SVSM that asks for more memory to do its work gets none,
  and the guest does not boot.
* An SEV-SNP guest with a virtual top of memory only boots where that is a
  power of two above all addresses of the memory map, and where the processor's
  MSR or Hyper-V's CPUID leaf 0x4000000C tells it.

## BIOS/MBR
In order to install Limine on a MBR device (which can just be a raw image
file), run `limine bios-install` as such:

```bash
limine bios-install <path to device/image>
```

The boot device must contain the `limine-bios.sys` and `limine.conf` files in
either a `boot/limine`, `boot`, `limine`, or root directory of one of the
partitions, formatted with a supported file system. See [CONFIG.md](CONFIG.md).

## BIOS/GPT
If using a GPT formatted device, create a partition on the GPT device (usually
of "BIOS boot" type) of at least 32KiB in size, and pass the 1-based number
of the partition to `limine bios-install` as a second argument; such as:

```bash
limine bios-install <path to device/image> <1-based stage 2 partition number>
```

The boot device must contain the `limine-bios.sys` and `limine.conf` files in
either a `boot/limine`, `boot`, `limine`, or root directory of one of the
partitions, formatted with a supported file system. See [CONFIG.md](CONFIG.md).

## BIOS/UEFI hybrid ISO creation
In order to create a hybrid ISO with Limine, place the
`limine-uefi-cd.bin`, `limine-bios-cd.bin`, `limine-bios.sys`, and
`limine.conf` files into a directory which will serve as the root of the
created ISO.
(`limine-bios.sys` and `limine.conf` must either be in the root, `limine`,
`boot`, or `boot/limine` directory; `limine-uefi-cd.bin` and
`limine-bios-cd.bin` can reside anywhere.)

After that, create a `<ISO root directory>/EFI/BOOT` directory and copy the
relevant Limine EFI executables over (such as `BOOTX64.EFI`).

Place any other file you want to be on the final ISO in said directory, then
run:
```
xorriso -as mkisofs -R -r -J -b <relative path of limine-bios-cd.bin> \
        -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
        -apm-block-size 2048 --efi-boot <relative path of limine-uefi-cd.bin> \
        -efi-boot-part --efi-boot-image --protective-msdos-label \
        <root directory> -o image.iso
```

*Note: `xorriso` is required.*

And do not forget to also run `limine bios-install` on the generated image:
```
limine bios-install image.iso
```

`<relative path of limine-bios-cd.bin>` is the relative path of
`limine-bios-cd.bin` inside the root directory.
For example, if it was copied in `<root directory>/boot/limine-bios-cd.bin`,
it would be `boot/limine-bios-cd.bin`.

`<relative path of limine-uefi-cd.bin>` is the relative path of
`limine-uefi-cd.bin` inside the root directory.
For example, if it was copied in
`<root directory>/boot/limine-uefi-cd.bin`, it would be
`boot/limine-uefi-cd.bin`.

## BIOS/PXE boot
The `limine-bios-pxe.bin` binary is a valid PXE boot image.
In order to boot Limine from PXE it is necessary to setup a DHCP server with
support for PXE booting. This can either be accomplished using a single DHCP
server or your existing DHCP server and a proxy DHCP server such as dnsmasq.

`limine.conf` and `limine-bios.sys` are expected to be on the server used for
boot.

With BIOS PXE, the TFTP server must support the `tsize` option (RFC 2349):
Limine asks for the size of every file before transferring it, and treats a
file whose size the server does not report as missing.

## UEFI/PXE boot
The `BOOT*.EFI` files are compatible with UEFI PXE.
The steps needed to boot Limine are the same as with BIOS PXE,
except that the `limine-bios.sys` file is not needed on the server.
`tsize` support is needed here too: Limine has the firmware find the size of
every file, which EDK2-based firmware only does through `tsize`.

## Configuration
The `limine.conf` file contains Limine's configuration.

More info on the format of `limine.conf` can be found in
[`CONFIG.md`](CONFIG.md).
