import re

from harness.api import check
from harness.elf import ElfFile
from harness.media import HostFile, Tree
from harness.ports import Drive
from cases._common import check_report_clean, entry, kernel_file
from cases.menu import boot_menu, menu_entry

# BIOSes doing what SeaBIOS does not: a boot record on the first disk makes
# them, then boots Limine's MBR from the second, or its CD.


MEDIA_OPTICAL = 1


def record_disk(t, record):
    path = t.path(f'{record}.img')
    with open(t.env.payload('bios', f'{record}.bin'), 'rb') as f:
        data = f.read()
    with open(path, 'wb') as f:
        f.write(data.ljust(1 << 20, b'\0'))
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
    m = t.boot(drives=[record_disk(t, f'quirk-{quirk}'), drive], **machine)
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


@check(ports=['bios'], tags=['memory'])
def bios_transfer_buffer_place(t):
    """The 32KiB that disks are read through are the first above Limine that
    cross no 64KiB boundary, which some BIOSes fail a transfer over [intent]."""
    with open(t.env.limine_elf('bios'), 'rb') as f:
        sym = ElfFile(f.read()).symbols()
    first = -(-sym['bss_end'][0] // 4096) * 4096
    if first // 0x10000 != (first + 0x7fff) // 0x10000:
        first = -(-first // 0x10000) * 0x10000
    m = boot_menu(t, 'timeout: no\n' + menu_entry(1, 'Only', 'x'))
    t.wait_text(m, 'ARROWS')
    t.expect_eq(int.from_bytes(m.read_phys(sym['xfer_buf'][0], 4), 'little'), first, 'the transfer buffer')


@check(ports=['bios'], tags=['memory'])
def bios_a20_null_command(t):
    """Turning A20 on through the keyboard controller, as Limine does where the
    BIOS refuses to, ends with the null command, 0xff, right after the output
    port's value, as UHCI controllers in legacy mode have it (UHCI 1.1, 5.2.1)
    [spec]."""
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    t.limine_files('timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x'), tree)
    trace = t.path('kbc.log')
    m = t.boot(drives=[record_disk(t, 'a20off-noint15'), Drive(t.boot_disk(tree).path)],
               extra=['-trace', f'pckbd_kbd_write_*,file={trace}'])
    check_report_clean(t, t.kernel_report(m, timeout=20))
    m.stop()
    with open(trace, errors='replace') as f:
        writes = re.findall(r'pckbd_kbd_write_(command|data)\b.*?(0x[0-9a-f]+)', f.read())
    if not writes:
        t.skip('QEMU traced no writes: built without its log trace backend')
    writes = [(kind, int(value, 16)) for kind, value in writes]
    t.require(('command', 0xd1) in writes, 'the output port written')
    after = writes[writes.index(('command', 0xd1)) + 1:][:2]
    t.check([kind for kind, _ in after] == ['data', 'command'] and after[1][1] == 0xff,
            f'the null command after the value: {after}')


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


@check(ports=['bios'], tags=['limine-protocol', 'disk', 'iso'])
def bios_boot_cd_as_fixed_disk(t):
    """The CD Limine booted from is an optical medium to the kernel though the
    BIOS gives it as a fixed disk [intent]."""
    r = boot_with_quirk(t, 'plaincd', cd=True)
    t.expect_eq(r.int('executable_file.media_type'), MEDIA_OPTICAL, 'the media type')


@check(ports=['bios'], tags=['limine-protocol', 'vbe'])
def vbe_modes_without_framebuffer(t):
    """A VBE mode that has a linear framebuffer by its attributes, but none by
    its address, 0 (VBE 3.0, PhysBasePtr), is passed over for the next one
    [intent]."""
    r = boot_with_quirk(t, 'novbe1024', display_dev='VGA,edid=off')
    t.expect_eq(r['framebuffer.0'].split()[0], '800x600x32', 'the mode after 1024x768')
