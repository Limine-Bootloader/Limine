import calendar
import re
import struct

from harness.api import check
from harness.elf import ElfFile
from harness.media import Fat, HostFile, Iso, Tree
from harness.ports import Drive, quoted
from harness.report import fnv1a
from cases._common import check_report_clean, entry, kernel_file, skip_without_trace_log, wait_panic
from cases.menu import boot_menu, menu_entry

# BIOSes doing what SeaBIOS does not: a boot record on the first disk makes
# them, then boots Limine's MBR from the second, or its CD.


MEDIA_OPTICAL = 1


def limine_symbols(t):
    with open(t.env.limine_elf('bios'), 'rb') as f:
        return ElfFile(f.read()).symbols()


def limine_end(t):
    """Where the pages of Limine's image end, in KiB."""
    return -(-limine_symbols(t)['bss_end'][0] // 4096) * 4


def record_disk(t, record, free_kib=0):
    """free_kib: the free base memory size quirk-lowered.bin is to give."""
    path = t.path(f'{record}.img')
    with open(t.env.payload('bios', f'{record}.bin'), 'rb') as f:
        data = f.read()
    if free_kib != 0:
        data = data[:438] + struct.pack('<H', free_kib) + data[440:]
    with open(path, 'wb') as f:
        f.write(data.ljust(1 << 20, b'\0'))
    return Drive(path, bootindex=1)


def quirk_machine(t, quirk, cd=False, free_kib=0, timeout='0', globals_='', extra_entry='', files=None, **machine):
    """Boot the check executable from the second disk, or from a CD."""
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full')), **(files or {})})
    t.limine_files(f'timeout: {timeout}\n{globals_}'
                   + entry('Test', path='boot():/boot/kernel.elf', cmdline='x', extra=extra_entry), tree)
    if cd:
        drive = Drive(t.iso(tree, hybrid=False).path, media='cdrom')
    else:
        drive = Drive(t.boot_disk(tree).path)
    return t.boot(drives=[record_disk(t, f'quirk-{quirk}', free_kib), drive], **machine)


def boot_with_quirk(t, quirk, **kwargs):
    """The report of the check executable, booted by quirk_machine()."""
    return boot_machine_with_quirk(t, quirk, **kwargs)[0]


def boot_machine_with_quirk(t, quirk, **kwargs):
    """boot_with_quirk()'s report, and the machine."""
    m = quirk_machine(t, quirk, **kwargs)
    r = t.kernel_report(m, timeout=20)
    t.check('Quirk in place before Limine' in m.stream('debugcon').text(), 'the quirk in place')
    check_report_clean(t, r)
    return r, m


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
    E820 calls it that (PXE 2.1, 4.4.6) [spec]; a size of 0 is none given,
    which leaves all below the EBDA to use [intent]."""
    top = 592 * 1024
    entries = memory_map(boot_with_quirk(t, 'rom'))
    held = [e for e in entries if e[0] < 0xa0000 and e[1] > top and e[2] != 'reserved']
    t.expect_eq(held, [], f'memory above {top:#x} used or usable')
    t.check(any(end == top for _, end, kind in entries if kind != 'reserved'), f'the rest used up to it: {entries}')
    entries = memory_map(boot_with_quirk(t, 'nofree'))
    t.check(any(base < 0xa0000 and end > top for base, end, kind in entries if kind != 'reserved'),
            f'no size given: memory above {top:#x} free: {entries}')


@check(ports=['bios'], tags=['memory'])
def bios_rom_memory_last_resort(t):
    """With all memory above Limine taken by option ROMs, theirs is used, as
    they may be done with it [intent]."""
    boot_with_quirk(t, 'lowered', free_kib=limine_end(t))


@check(ports=['bios'], tags=['memory'])
def bios_free_memory_short(t):
    """A BIOS with less free base memory than Limine itself takes up has it
    stop and say so [user]."""
    end = limine_end(t)
    msg, _ = wait_panic(t, quirk_machine(t, 'lowered', free_kib=end - 4))
    t.expect_eq(msg, f'The BIOS reports {end - 4}KiB of free base memory, {end}KiB are needed', 'panic')


@check(ports=['bios'], tags=['memory'])
def bios_transfer_buffer_place(t):
    """The 32KiB that disks are read through are the first above Limine that
    cross no 64KiB boundary, which some BIOSes fail a transfer over [intent]."""
    first = limine_end(t) * 1024
    if first // 0x10000 != (first + 0x7fff) // 0x10000:
        first = -(-first // 0x10000) * 0x10000
    m = boot_menu(t, 'timeout: no\n' + menu_entry(1, 'Only', 'x'))
    t.wait_text(m, 'ARROWS')
    pointer = m.read_phys(limine_symbols(t)['xfer_buf'][0], 4)
    t.expect_eq(int.from_bytes(pointer, 'little'), first, 'the transfer buffer')


@check(ports=['bios'], tags=['memory'])
def bios_a20_null_command(t):
    """Turning A20 on through the keyboard controller, as Limine does where the
    BIOS refuses to, ends with the null command, 0xff, right after the output
    port's value, as UHCI controllers in legacy mode have it (UHCI 1.1, 5.2.1)
    [spec]."""
    skip_without_trace_log(t)
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    t.limine_files('timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x'), tree)
    trace = t.path('kbc.log')
    m = t.boot(drives=[record_disk(t, 'a20off-noint15'), Drive(t.boot_disk(tree).path)],
               extra=['-trace', f'pckbd_kbd_write_*,file={quoted(trace)}'])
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
def bios_drive_parameters_clear_cx(t):
    """Stage 1 loads stage 2 even when INT 13h AH=48h clears CX, as on an
    HP Pavilion dv6-6c35dx booting from its SATA disk [intent]."""
    boot_with_quirk(t, 'cx48')


@check(ports=['bios'], tags=['disk'])
def bios_reads_clear_cx(t):
    """Stage 1 keeps its sector count when INT 13h AH=42h clears CX on
    each read [intent]."""
    boot_with_quirk(t, 'cx42')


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


@check(ports=['bios'], tags=['limine-protocol'])
def bios_clock_busy(t):
    """The date at boot is given though the BIOS fails to read its date or its
    time at first, the clock being in the middle of an update (Ralf Brown's
    Interrupt List 61, INT 1Ah AH=02h) [spec]; a clock that is not running
    gives 0 [intent]."""
    base = calendar.timegm((2001, 2, 3, 4, 5, 6))
    for quirk in ('busydate', 'busytime', 'busydateagain'):
        date = boot_with_quirk(t, quirk, extra=['-rtc', 'base=2001-02-03T04:05:06']).int('date_at_boot')
        t.check(base <= date <= base + 60, f'{quirk}: date at boot {date}, RTC started at {base}')
    t.expect_eq(boot_with_quirk(t, 'noclock').int('date_at_boot'), 0, 'no clock running: date at boot')


@check(ports=['bios'], tags=['console', 'serial'])
def bios_serial_port_unnamed(t):
    """With serial: yes, a UART at port 0x3f8 is used though neither the SPCR
    nor the BIOS data area names it; one elsewhere, with nothing at 0x3f8, is
    not, and the boot goes on without [intent]."""
    loading = 'limine: Loading executable'
    _, m = boot_machine_with_quirk(t, 'noserial', globals_='serial: yes\n')
    t.check(loading in t.serial_plain(m), 'output on the UART at 0x3f8')
    m.stop()
    _, m = boot_machine_with_quirk(t, 'noserial', globals_='serial: yes\n',
                                   extra=['-global', 'isa-serial.iobase=0x2f8'])
    t.check(loading not in t.serial_plain(m), 'no output on a UART at 0x2f8')


@check(ports=['bios'], tags=['limine-protocol', 'vbe'])
def vbe_edid_checksum_wrong(t):
    """The display's preferred mode is taken from its EDID, which is passed
    on, though its checksum is wrong [intent]. An extension block with a wrong
    checksum is left out [intent]."""
    display = 'VGA,xres=800,yres=600'
    good = boot_with_quirk(t, 'halves', display_dev=display)
    r = boot_with_quirk(t, 'badedid', display_dev=display)
    t.expect_eq(r['framebuffer.0'].split()[0], '800x600x32', "the EDID's mode")
    t.expect_eq(r.int('framebuffer.edid_size'), 128, 'the EDID passed on')
    t.check(r.get('framebuffer.edid_hash') != good['framebuffer.edid_hash'], 'the EDID passed on as it is')


@check(ports=['bios'], tags=['limine-protocol', 'vbe'])
def vbe_edid_extension(t):
    """The EDID is passed on with the extension block that it says it has [spec],
    but for a BIOS that gives the base block in its place."""
    for quirk, blocks in (('halves', 2), ('baseedid', 1)):
        r = boot_with_quirk(t, quirk, display_dev='VGA')
        t.expect_eq(r['framebuffer.edid_extensions'], '1', f'{quirk}: extension blocks announced')
        t.expect_eq(r.int('framebuffer.edid_size'), 128 * blocks, f'{quirk}: size of the EDID passed on')


@check(ports=['bios'], tags=['limine-protocol', 'vbe', 'menu'])
def vbe_rows_of_part_pixels(t):
    """A VBE mode whose rows are not a whole number of pixels long, which VBE
    3.0 does not ask for (LinBytesPerScanLine) [spec], is used and listed as
    it is. The menu, which cannot draw in one of 32 bits per pixel, is shown
    in text mode [intent]."""
    for resolution, want in (('800x600x24', '800x600x24 pitch=2432'), ('1024x768x32', '1024x768x32 pitch=4098')):
        r, m = boot_machine_with_quirk(t, 'oddpitch', extra_entry=f'resolution: {resolution}',
                                       display_dev='VGA,edid=off')
        m.stop()
        t.check(r['framebuffer.0'].startswith(want), f'{resolution}: {r["framebuffer.0"]}')
        t.check(any(mode.startswith(want) for mode in r.indexed('framebuffer.0.mode')), f'{resolution}: listed')
    m = quirk_machine(t, 'oddpitch', timeout='no', display_dev='VGA,edid=off')
    t.wait_text(m, 'ARROWS')
    img = m.screendump()
    t.expect_eq((img.width, img.height), (720, 400), 'the menu in text mode')
    m.press('ret')
    t.check(t.kernel_report(m)['framebuffer.0'].startswith('1024x768x32 pitch=4098'), 'booted from the menu')


def full_medium(t, sectors):
    """A disk image that is one FAT12 volume of so many sectors, and what the
    one file in it, /last.bin, holds, down to the last of them."""
    path = t.path('medium.img')

    def build(files):
        with open(path, 'wb') as f:
            f.truncate(sectors * 512)
        Fat(12, files=files, cluster_sectors=1).write_into(path, 0, sectors * 512, t.workdir)

    build({})
    with open(path, 'rb') as f:
        reserved, fats, roots, _, _, fat = struct.unpack_from('<HBHHBH', f.read(512), 14)
    data = b''.join(struct.pack('<I', i).ljust(512, bytes([i % 251 + 1]))
                    for i in range(sectors - reserved - fats * fat - roots * 32 // 512))
    build({'/last.bin': data})
    with open(path, 'rb') as f:
        t.require(f.read().endswith(data[-512:]), 'the file in the last sectors')
    return path, data


@check(ports=['bios'], tags=['disk'])
def bios_medium_ends_within_transfer(t):
    """The last sectors of a disk are read where the BIOS gives no size for it,
    or too large a one, and no transfer of Limine's ends with them, without
    reading past them over and over [intent]."""
    path, data = full_medium(t, 2053)
    config = 'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', modules=[('hdd(3:0):/last.bin', None)])
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    disk = t.boot_disk(t.limine_files(config, tree))
    for quirk in ('nosize', 'largesize'):
        m = t.boot(drives=[record_disk(t, f'quirk-{quirk}'), Drive(disk.path), Drive(path)])
        r = t.kernel_report(m, timeout=20)
        check_report_clean(t, r)
        t.expect_eq(r['module.00.hash'], fnv1a(data), f'{quirk}: the contents of the file')
        failed = m.stream('debugcon').text().count('!')
        t.note(f'{quirk}: {failed} reads failed')
        t.check(0 < failed <= 20, f'{quirk}: {failed} reads failed')
        m.stop()


@check(ports=['bios'], tags=['disk', 'iso'])
def bios_cd_as_fixed_disk(t):
    """A CD that the BIOS gives as a fixed disk, one past those it counts, is
    an optical drive too where Limine did not boot from it [user]."""
    data = b'module on the CD\n' * 1000
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    t.limine_files('timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf',
                                          modules=[('odd(1:):/m.bin', None)]), tree)
    iso = Iso({'/m.bin': data}, hybrid=False)
    iso.build(t.path('data.iso'), t.workdir)
    m = t.boot(drives=[record_disk(t, 'quirk-plaincdhdd'), Drive(t.boot_disk(tree).path),
                       Drive(t.path('data.iso'), media='cdrom')])
    r = t.kernel_report(m, timeout=20)
    check_report_clean(t, r)
    t.expect_eq(r['module.00.hash'], fnv1a(data), 'the contents of the module')
    t.expect_eq(r.int('module.00.media_type'), MEDIA_OPTICAL, 'the media type')
