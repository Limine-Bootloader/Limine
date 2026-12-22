from harness.api import check
from harness.media import HostFile, Tree
from harness.ports import Drive
from cases._common import check_report_clean, entry, kernel_file

# BIOSes doing what SeaBIOS does not: a boot record on the first disk makes
# them, then boots Limine's MBR from the second, or its CD.


def quirk_disk(t, quirk):
    path = t.path(f'{quirk}.img')
    with open(t.env.payload('bios', f'quirk-{quirk}.bin'), 'rb') as f:
        record = f.read()
    with open(path, 'wb') as f:
        f.write(record.ljust(1 << 20, b'\0'))
    return Drive(path, bootindex=1)


def boot_with_quirk(t, quirk, cd=False, **machine):
    """Boot the check executable from the second disk, or from a CD; return
    its report."""
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    t.limine_files('timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x'), tree)
    if cd:
        drive = Drive(t.iso(tree, hybrid=False).path, media='cdrom')
    else:
        drive = Drive(t.boot_disk(tree).path)
    m = t.boot(drives=[quirk_disk(t, quirk), drive], **machine)
    r = t.kernel_report(m, timeout=20)
    t.check('Quirk in place before Limine' in m.stream('debugcon').text(), 'the quirk in place')
    check_report_clean(t, r)
    return r


def memory_map(r):
    """(base, end, type) of each entry."""
    return [(int(base, 16), int(base, 16) + int(length, 16), kind)
            for base, length, kind in (v.split() for v in r.indexed('memmap'))]


@check(ports=['bios'], tags=['memory'])
def bios_unaligned_memory_map(t):
    """Usable memory ending off a page boundary, here at 0x1ffdfc00, still
    leaves usable and bootloader reclaimable entries page aligned
    (PROTOCOL.md) [spec]."""
    entries = memory_map(boot_with_quirk(t, 'e820', memory='512M'))
    for base, end, kind in entries:
        if kind in ('usable', 'bootloader_reclaimable'):
            t.check(base % 4096 == 0 and end % 4096 == 0, f'{kind} {base:#x}-{end:#x} page aligned')
    t.check(any(end > 0x1ff00000 for _, end, kind in entries if kind == 'bootloader_reclaimable'),
            f'Limine used the memory below the unaligned end: {entries}')


@check(ports=['bios'], tags=['memory'])
def bios_rom_memory_left_alone(t):
    """Memory an option ROM took below the EBDA, lowering the free base memory
    size to 592KiB for it, is neither used nor handed on as usable, though
    E820 calls it that (PXE 2.1, 4.4.6) [spec]; a size of 0, leaving Limine
    nothing to work with, is not held to [intent]."""
    top = 592 * 1024
    entries = memory_map(boot_with_quirk(t, 'rom'))
    held = [e for e in entries if e[0] < 0xa0000 and e[1] > top and e[2] != 'reserved']
    t.expect_eq(held, [], f'memory above {top:#x} used or usable')
    t.check(any(end == top for _, end, kind in entries if kind != 'reserved'), f'the rest used up to it: {entries}')
    boot_with_quirk(t, 'nofree')


@check(ports=['bios'], tags=['disk'])
def bios_reads_retried(t):
    """Reads failing until the drive is reset, once stage 1 has made its 63 of
    a sector each, are tried again (Ralf Brown's Interrupt List 61, INT 13h
    AH=02h) [intent]."""
    boot_with_quirk(t, 'badreads')


@check(ports=['bios'], tags=['disk', 'iso'])
def bios_cd_reads_retried(t):
    """Reads of a CD failing until the drive is reset, and always where they
    are of more than 8 sectors, are tried again, and with fewer sectors, by
    stage 1 too [intent]."""
    boot_with_quirk(t, 'badcd', cd=True)


@check(ports=['bios'], tags=['disk', 'iso'])
def bios_upper_halves_destroyed(t):
    """An INT 13h that destroys the upper halves of the 32-bit registers, as
    Hyper's authors saw a Samsung NF110's do, does not stop the boot, from a
    disk or a CD [intent]."""
    boot_with_quirk(t, 'halves')
    boot_with_quirk(t, 'halvescd', cd=True)
