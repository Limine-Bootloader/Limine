import re
import struct

from harness.api import check
from harness.media import HostFile
from harness.ports import quoted
from cases._common import boot_entry, check_report_clean, entry, kernel_file, wait_panic

# Remapping units that Limine turns off at hand-off without the Keep IOMMU
# request and that do not do as told: listed by a DMAR or IVRS table given to
# QEMU, at registers that do not answer or that memory stands in for.

# Where SeaBIOS puts q35's ECAM window, bus 255's configuration space: with
# nothing on that bus, every read there gives all ones. On UEFI the EFI probe
# finds the window in the MCFG.
NOT_ANSWERING = 0xbff00000


def acpi_table(signature, revision, body):
    raw = bytearray(struct.pack('<4sIBB6s8sI4sI', signature, 36 + len(body), revision, 0, b'LIMINE',
                                b'TESTIOMM', 1, b'LMNT', 1) + body)
    raw[9] = -sum(raw) & 0xff
    return bytes(raw)


def dmar(*bases):
    """A DMAR (Intel VT-d 5.20 section 8.1) with remapping units whose registers
    are at bases (section 8.3), the last one for every PCI device."""
    units = [struct.pack('<HHBBHQ', 0, 16, base == bases[-1], 0, 0, base) for base in bases]
    return acpi_table(b'DMAR', 1, struct.pack('<BB10s', 38, 0, bytes(10)) + b''.join(units))


def ivrs(base):
    """An IVRS (AMD IOMMU 3.11 section 5.2) with one IVHD block of type 10h,
    its registers at base (section 5.2.2.1)."""
    return acpi_table(b'IVRS', 2, struct.pack('<I8sBBHHHQHHI', 0, bytes(8), 0x10, 0, 24, 0x10, 0x40, base, 0,
                                              0, 0))


def table_file(t, name, data):
    path = t.path(name)
    with open(path, 'wb') as f:
        f.write(data)
    return path


@check(ports=['uefi-x86-64'], tags=['uefi', 'gterm', 'iommu', 'memory'])
def iommu_page_tables_run_out(t):
    """Where remapping units are too many, and too far apart, for the page
    tables that Limine has left once boot services are gone, its panic still
    shows."""
    from cases.chainload import probe_then_limine
    from cases.multiboot import mb2_kernel
    from cases.uefi import UNMAP_HIGH
    table = table_file(t, 'dmar.bin', dmar(*((512 + i) << 30 for i in range(40))))
    config = 'timeout: 0\n' + entry('Test', protocol='multiboot2', path='boot():/kernel')
    m = probe_then_limine(t, UNMAP_HIGH, config, {'/kernel': HostFile(mb2_kernel(t))}, machine='q35',
                          extra=['-acpitable', f'file={quoted(table)}'])
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, 'efi_pt: No page tables are left to map devices with', 'panic')


@check(ports=['bios', 'uefi-ia32', 'uefi-x86-64'], tags=['limine-protocol', 'iommu'])
def iommu_unit_not_answering(t):
    """A remapping unit whose registers read all ones, which no working unit's
    reserved bits do (Intel VT-d 5.20 section 11.4.4.2, AMD IOMMU 3.11
    sections 3.4.1 and 3.4.16), is not answering, and is left alone rather
    than waited for, with a message where one can be seen [intent]."""
    from cases.chainload import probe_then_limine
    config = 'timeout: 0\nserial: yes\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x')
    for name, label, table in (('vtd', 'VT-d', dmar(NOT_ANSWERING)), ('amdvi', 'AMD-Vi', ivrs(NOT_ANSWERING))):
        machine = {'machine': 'q35', 'extra': ['-acpitable', f'file={quoted(table_file(t, name + ".bin", table))}']}
        if t.port.is_uefi:
            m = probe_then_limine(t, f'name:{name} deadiommu:{name}', config,
                                  {'/boot/kernel.elf': HostFile(kernel_file(t, 'nokeepiommu'))}, **machine)
        else:
            m, _ = boot_entry(t, config, kernel_variant='nokeepiommu', **machine)
        r = t.kernel_report(m)
        check_report_clean(t, r)
        if name == 'vtd':
            t.expect_eq(r['x86.vtd.0.gsts'], 'ffffffff', 'VT-d: the unit reads all ones')
        else:
            t.expect_eq(r['x86.amdvi.0'].split()[3], 'ffffffffffffffff', 'AMD-Vi: the unit reads all ones')
        # Past ExitBootServices(), UEFI Limine has nowhere to print to.
        if not t.port.is_uefi:
            t.check(f'iommu: {label} unit at {NOT_ANSWERING:#x} does not answer, skipped'
                    in t.serial_plain(m), f'{label}: the message on the serial line')
        m.stop()


@check(ports=['uefi-ia32', 'uefi-x86-64'], tags=['limine-protocol', 'iommu'])
def iommu_unit_not_stopping(t):
    """A remapping unit that never acts on being told to stop, here memory
    the EFI probe sets up as a unit left on, is waited for a bounded time and
    moved past [intent]: VT-d translation and then interrupt remapping are
    asked off, the second command carrying the translation the unit still
    shows, as each command changes one field of the status (Intel VT-d 5.20
    section 11.4.4.1) [spec], and queued invalidation, whose queue never
    drains, is left on (section 6.5.2) [spec]; AMD-Vi is turned off all the
    same once its engines do not stop [intent]."""
    from cases.chainload import probe_then_limine
    config = 'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x')
    files = {'/boot/kernel.elf': HostFile(kernel_file(t, 'nokeepiommu'))}
    for name, table in (('vtd', dmar(0)), ('amdvi', ivrs(0))):
        path = table_file(t, f'{name}.bin', table)
        m = probe_then_limine(t, f'name:{name} fakeiommu:{name}', config, files, machine='q35',
                              extra=['-acpitable', f'file={quoted(path)}'])
        r = t.kernel_report(m)
        check_report_clean(t, r)
        t.check(re.search(r'K fakeiommu=[0-9a-f]+\r?\n', m.stream('debugcon').text()),
                f'{name}: the probe set the unit up')
        if name == 'vtd':
            t.expect_eq(r['x86.vtd.0.gcmd'], '84000000', 'VT-d: the last command, interrupt remapping off')
        else:
            _, control, _, _ = r['x86.amdvi.0'].split()
            t.expect_eq(int(control, 16) & 0xffffffff, 0, 'AMD-Vi: its control register at entry')
        m.stop()
