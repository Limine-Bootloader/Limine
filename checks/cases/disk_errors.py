import gzip
import re
import struct

from harness.api import check
from harness.media import Disk, Fat, HostFile, Part, Tree
from harness.ports import ALL_PORTS, UEFI_PORTS, Drive
from harness.report import fnv1a
from cases._common import check_report_clean, entry, kernel_file, wait_panic
from cases.chainload import probe_then_limine

# Disks that fail Limine's reads: sectors the medium will not deliver, a disk
# smaller than the transfers Limine sizes up its drives with, and one whose
# firmware refuses the transfers its granularity implies.

MODULE = bytes(range(251)) * (2 * 1024 * 1024 // 251)


def failing_disk(t, files, config, bad=None):
    """A boot disk holding files, through QEMU's blkdebug driver failing every
    read that covers the fifth sector of the data of bad, one of them, or else
    of the last; a megabyte of padding keeps the failing sector clear of the
    firmware's and Limine's reads ahead of what comes before."""
    tree = Tree()
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, 'full')))
    t.limine_files(config, tree)
    tree.add('/boot/padding', bytes(1 << 20))
    for path, data in files.items():
        tree.add(path, data)
    disk = t.boot_disk(tree)
    with open(disk.path, 'rb') as f:
        image = f.read()
    at = image.find(files[bad or list(files)[-1]][:4096])
    t.require(at > 0, 'the file to fail found in the image')
    rules = t.path('blkdebug.conf')
    with open(rules, 'w') as f:
        f.write(f'[inject-error]\nevent = "read_aio"\nerrno = "5"\nsector = "{at // 512 + 4}"\n')
    return f'blkdebug:{rules}:{disk.path}'


@check(ports=ALL_PORTS, tags=['disk', 'hostile'])
def disk_read_errors(t):
    """A module whose data the medium cannot deliver ends the boot with a
    panic [intent], whether read as it is or inflated."""
    for path, data in (('boot():/boot/m.bin', MODULE), ('$boot():/boot/m.bin', gzip.compress(MODULE, 0, mtime=0))):
        config = 'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', modules=[(path, None)])
        disk = failing_disk(t, {'/boot/m.bin': data}, config)
        m = t.boot(drives=[Drive(disk, bootindex=1)])
        msg, _ = wait_panic(t, m)
        t.expect_eq(msg, 'fat32: cluster chain read failed (corrupted filesystem?)', f'{path}: the failed read')
        m.stop()


def numbered(first, sectors):
    """Sectors that no two of are alike, each starting with its number."""
    return b''.join(struct.pack('<I', first + i).ljust(512, bytes([i % 251 + 1])) for i in range(sectors))


@check(ports=ALL_PORTS, tags=['disk', 'hostile'])
def disk_bad_sector_beside_files(t):
    """Files that lie on either side of a sector that cannot be read are read
    all the same, however close to it [intent]."""
    files = {'/boot/before.bin': numbered(0, 100), '/boot/bad.bin': numbered(1000, 9),
             '/boot/after.bin': numbered(2000, 100)}
    modules = ['/boot/before.bin', '/boot/after.bin']
    config = 'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf',
                                    modules=[(f'boot():{path}', None) for path in modules])
    m = t.boot(drives=[Drive(failing_disk(t, files, config, '/boot/bad.bin'), bootindex=1)])
    r = t.kernel_report(m)
    check_report_clean(t, r)
    for i, path in enumerate(modules):
        t.expect_eq(r[f'module.{i:02}.hash'], fnv1a(files[path]), f'{path}: contents')


@check(ports=['bios'], tags=['disk'])
def disk_smaller_than_transfers(t):
    """A disk smaller than the 32KiB Limine reads to size up its transfers
    does not stop the boot [intent]."""
    tiny = t.path('tiny.img')
    with open(tiny, 'wb') as f:
        f.write(b'\0' * 510 + b'\x55\xaa' + b'\0' * (16384 - 512))
    tree = Tree()
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, 'full')))
    t.limine_files('timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x'), tree)
    disk = t.boot_disk(tree)
    m = t.boot(drives=[Drive(disk.path, bootindex=1), Drive(tiny)])
    r = t.kernel_report(m)
    check_report_clean(t, r)


@check(ports=UEFI_PORTS, tags=['disk'])
def disk_refused_transfers(t):
    """[user] A disk whose firmware fails reads over 16KiB despite a transfer
    length granularity of 512 blocks, here one the EFI probe installs, still
    has its partitions found, and the size they imply is given up at the first
    [intent]."""
    limit = 0x4000
    part = Part(size_mb=1, fs=Fat(12, files={'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))}))
    Disk('gpt', 3, parts=[part]).build(t.path('fakedisk.img'), t.workdir)
    path = f'guid({part.guid}):/boot/kernel.elf'
    m = probe_then_limine(t, f'name:fakedisk fakedisk:{limit:x}:fakedisk.img',
                          'timeout: 0\n' + entry('Test', path=path, cmdline='x'),
                          {'/fakedisk.img': HostFile(t.path('fakedisk.img'))})
    r = t.kernel_report(m)
    check_report_clean(t, r)
    refused = re.findall(r'K fakedisk\.refused=([0-9a-f]+)', m.stream(t.kernel_channel).text())
    t.check(any(int(size, 16) > limit for size in refused), f'reads over the limit tried and failed: {refused}')
    t.expect_eq(refused.count('40000'), 1, f'reads of the 256KiB that the granularity implies: {refused}')
