import gzip
import hashlib
import re

from harness.api import check
from harness.report import fnv1a, unescape
from harness.media import HostFile
from cases._common import boot_kernel, check_report_clean, entry, kernel_file, read
from cases.uefi import UNMAP_HIGH

# Memory above 4GiB as the Limine protocol's modules can use it; with the RAM
# below 4GiB cut to 128MiB, modules larger than that are loaded above it.
# The 32-bit ports reach it only through Limine's 64-bit copy routines.

LOW_RAM = 128 << 20
PERIOD = bytes((i * 7 + 3) % 251 for i in range(251))


def pattern(size):
    """size bytes of a 251-byte period: no power-of-2 stride repeats it, and
    gzip shrinks it to almost nothing."""
    return (PERIOD * (size // len(PERIOD) + 1))[:size]


@check(ports=['bios', 'uefi-ia32', 'uefi-x86-64'], tags=['limine-protocol', 'memory'], timeout=300)
def modules_above_4g(t):
    """Modules too large for the memory below 4GiB are put above it, whole:
    one read as it is, one decompressed as it is read, its buffer grown as it
    fills, and one compressed with a hash, checked where it lies before it is
    decompressed [intent]."""
    plain = pattern(140 << 20)
    unpacked = pattern(150 << 20)
    packed = gzip.compress(unpacked, 9, mtime=0)
    stored = pattern(130 << 20)
    hashed = gzip.compress(stored, 0, mtime=0)
    mods = [('boot():/boot/plain.bin', 'plain'), ('$boot():/boot/packed.gz', 'packed'),
            (f'$boot():/boot/hashed.gz#{hashlib.blake2b(hashed).hexdigest()}', 'hashed')]
    r, m, disk = boot_kernel(
        t, files={'/boot/plain.bin': plain, '/boot/packed.gz': packed, '/boot/hashed.gz': hashed}, modules=[],
        memory='1536M', timeout=240, disk_kwargs={'size_mb': 360},
        entry_text=entry('Test', path='boot():/boot/kernel.elf', cmdline='x', modules=mods),
        machine_kwargs={'machine_opts': [f'max-ram-below-4g={LOW_RAM >> 20}M']})
    check_report_clean(t, r)
    hhdm = int(r['hhdm.offset'], 16)
    for i, data in enumerate((plain, unpacked, stored)):
        prefix = f'module.{i:02}'
        phys = int(r[prefix + '.address'], 16) - hhdm
        t.check(phys >= 1 << 32, f'{prefix} above 4GiB: {phys:#x}')
        t.expect_eq(r.int(prefix + '.size'), len(data), f'{prefix} size')
        t.expect_eq(r[prefix + '.hash'], fnv1a(data), f'{prefix} contents')


@check(ports=['uefi-x86-64'], tags=['limine-protocol', 'uefi', 'memory'],
       each={'commands': ('nothing', 'unmapfree', 'unmaphigh', 'unmaphigh-unmaptables')})
def modules_above_4g_first(t, commands):
    """Modules go above 4GiB wherever there is room, though there is some
    below, also where the firmware maps nothing above 4GiB, no free memory, or
    none of its page tables."""
    from cases.chainload import probe_then_limine
    data = pattern(5 << 20)
    config = 'timeout: 0\n' + entry('Test', path='boot():/kernel.elf', modules=[('boot():/module', 'x')])
    commands = commands.replace('nothing', '').replace('unmaphigh', UNMAP_HIGH).replace('-', ' ')
    m = probe_then_limine(t, commands, config, {'/kernel.elf': HostFile(kernel_file(t, 'full')), '/module': data},
                          memory='6G')
    r = t.kernel_report(m)
    check_report_clean(t, r)
    phys = int(r['module.00.address'], 16) - int(r['hhdm.offset'], 16)
    t.check(phys >= 1 << 32, f'the module above 4GiB: {phys:#x}')
    t.expect_eq(r['module.00.hash'], fnv1a(data), 'its contents')


def boot_efi_image(t, commands, padding=0, **machine):
    """Boot an EFI image, with that many bytes after it, by a Limine behind the
    EFI probe, and return where LoadImage() was given it."""
    from cases.chainload import probe, probe_report, probe_then_limine
    config = 'timeout: 0\n' + entry('Probe', protocol='efi', path='boot():/image.efi', cmdline='name:inner info')
    image = read(probe(t).path) + bytes(padding)
    r = probe_report(t, probe_then_limine(t, commands, config, {'/image.efi': image}, **machine))
    t.expect_eq(r['name'], 'inner', 'the image ran')
    path = unescape(r['loaded_image_device_path'])
    return int(re.match(r'MemoryMapped\(\w+,(\w+),', path)[1], 16)


@check(ports=['uefi-x86-64', 'uefi-aarch64', 'uefi-riscv64', 'uefi-loongarch64'], tags=['chainload', 'uefi', 'memory'])
def efi_image_with_room_below_4g(t):
    """On x86-64, an EFI image goes below 4GiB where it fits, as the firmware,
    which reads it, may map nothing above. Elsewhere, where there need not be
    memory below 4GiB, it goes to the top of memory."""
    base = boot_efi_image(t, '', memory='6G')
    t.expect_eq(base < 1 << 32, t.port.name == 'uefi-x86-64', f'the image, at {base:#x}, below 4GiB')


@check(ports=['uefi-x86-64'], tags=['chainload', 'uefi', 'memory'],
       each={'commands': ('nothing', 'unmapfree', 'unmaphigh', 'unmaphigh-unmaptables')})
def efi_image_above_4g(t, commands):
    """An EFI image too large for the memory below 4GiB goes above it, also
    where the firmware, which reads it there, maps nothing above 4GiB, no free
    memory, or none of its page tables."""
    commands = commands.replace('nothing', '').replace('unmaphigh', UNMAP_HIGH).replace('-', ' ')
    base = boot_efi_image(t, commands, padding=48 << 20, memory='1536M',
                          machine_opts=[f'max-ram-below-4g={LOW_RAM >> 20}M'])
    t.check(base >= 1 << 32, f'the image above 4GiB: {base:#x}')
