import struct

from harness.api import check
from harness.media import HostFile, Iso, Tree
from harness.ports import ALL_PORTS, Drive
from harness.report import fnv1a
from cases._common import check_report_clean, entry, kernel_file, menu_boot, menu_config

# ISO 9660 layouts xorriso does not make for small files, made by editing
# what it does (ECMA-119 6th edition): a file recorded in several extents,
# each record but the last flagged multi-extent (10.1.7), and a directory
# spanning more than one sector, each record wholly within one (7.8.1.2).

SECTOR = 2048
DIRECTORY = 0x02
MULTI_EXTENT = 0x80
# The root directory's record in the primary volume descriptor (9.4.19).
ROOT_RECORD = 16 * SECTOR + 156
PLAIN = ['-iso-level', '3', '-relaxed-filenames']


def records(sector):
    """(offset, record) of each directory record in a sector."""
    out, i = [], 0
    while i < SECTOR and sector[i] != 0:
        out.append((i, sector[i:i + sector[i]]))
        i += sector[i]
    return out


def with_extent(record, lba, size, flags):
    r = bytearray(record)
    struct.pack_into('<I', r, 2, lba)
    struct.pack_into('>I', r, 6, lba)
    struct.pack_into('<I', r, 10, size)
    struct.pack_into('>I', r, 14, size)
    r[25] = flags
    return bytes(r)


def split_into_extents(image, name, order):
    """The root directory's record of name, recorded instead as one extent
    per sector of its data, taken in the given order of those sectors.
    Returns the data the file then holds."""
    root_lba, root_size = struct.unpack_from('<I', image, 16 * SECTOR + 156 + 2)[0], \
        struct.unpack_from('<I', image, 16 * SECTOR + 156 + 10)[0]
    t_sector = root_lba * SECTOR
    sector = bytes(image[t_sector:t_sector + SECTOR])
    recs = records(sector)
    at, rec = next((o, r) for o, r in recs if r[33:33 + r[32]] == name)
    lba, size = struct.unpack_from('<I', rec, 2)[0], struct.unpack_from('<I', rec, 10)[0]
    assert size == len(order) * SECTOR
    parts = [with_extent(rec, lba + s, SECTOR, rec[25] | (MULTI_EXTENT if i + 1 < len(order) else 0))
             for i, s in enumerate(order)]
    rebuilt = sector[:at] + b''.join(parts) + sector[at + len(rec):]
    used = sum(len(r) for _, r in recs) + len(rec) * (len(order) - 1)
    assert used <= SECTOR and root_size >= SECTOR
    image[t_sector:t_sector + SECTOR] = rebuilt[:SECTOR].ljust(SECTOR, b'\0')
    data = image[lba * SECTOR:(lba + len(order)) * SECTOR]
    return b''.join(data[s * SECTOR:(s + 1) * SECTOR] for s in order)


@check(ports=ALL_PORTS, tags=['fs', 'iso9660'])
def iso9660_extents_and_long_directories(t):
    """A file in three extents, out of the order of its sectors on the disc,
    reads as its records give them; a file whose record lies in a
    directory's second sector, past the zeros ending the first, is found."""
    multi = b''.join(bytes([i]) * SECTOR for i in (0x11, 0x22, 0x33))
    last = b'the last file of a long directory\n' * 30
    files = {'/MULTI.BIN': multi, '/DIR/ZZZ_LAST.BIN': last}
    for i in range(80):
        files[f'/DIR/FILE_NUMBER_{i:02}.BIN'] = b'x'
    iso = Iso(files, volid='LAYOUTCD', hybrid=False, rock_ridge=False, joliet=False, extra_args=PLAIN)
    path = t.path('layout.iso')
    iso.build(path, t.workdir)
    with open(path, 'r+b') as f:
        image = bytearray(f.read())
        expected = split_into_extents(image, b'MULTI.BIN;1', (2, 0, 1))
        f.seek(0)
        f.write(image)
    tree = Tree()
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, 'full')))
    mods = [('odd(1:):/multi.bin', 'multi'), ('odd(1:):/dir/zzz_last.bin', 'last')]
    t.limine_files('timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x', modules=mods), tree)
    boot = t.boot_disk(tree)
    m = t.boot(drives=[Drive(boot.path, bootindex=1), Drive(path, media='cdrom')])
    r = t.kernel_report(m)
    check_report_clean(t, r)
    t.expect_eq((r.int('module.00.size'), r['module.00.hash']), (len(expected), fnv1a(expected)),
                '[spec] the extents read in the order recorded')
    t.expect_eq(r['module.01.hash'], fnv1a(last), "[spec] the record in the directory's second sector found")


def directory_records(image):
    """(offset, extent, length) of every record of a directory in image: in
    the volume descriptor, in the parent, and its own and its children's `.`
    and `..`."""
    out, todo, seen = [], [ROOT_RECORD], set()
    while todo:
        at = todo.pop()
        lba, size = struct.unpack_from('<I', image, at + 2)[0], struct.unpack_from('<I', image, at + 10)[0]
        out.append((at, lba, size))
        if lba in seen:
            continue
        seen.add(lba)
        for start in range(lba * SECTOR, lba * SECTOR + size, SECTOR):
            todo += [start + o for o, r in records(image[start:start + SECTOR]) if r[25] & DIRECTORY]
    return out


def set_length(image, at, length):
    struct.pack_into('<I', image, at + 10, length)
    struct.pack_into('>I', image, at + 14, length)


def edited_iso(t, label, files, edit):
    """The path of a plain image of files, which edit() has changed."""
    path = t.path(f'{label}.iso')
    Iso(files, volid=label, hybrid=False, rock_ridge=False, joliet=False, extra_args=PLAIN).build(path, t.workdir)
    with open(path, 'r+b') as f:
        image = bytearray(f.read())
        edit(image)
        f.seek(0)
        f.write(image)
    return path


@check(ports=ALL_PORTS, tags=['fs', 'iso9660'])
def iso9660_directory_lengths_cut(t):
    """[user] Directories of one sector and of several whose recorded lengths
    end with their last records, rather than with the sectors those are in
    (7.8.1.4), are read whole: on one volume all of them, on the other all but
    the root."""
    data = {name: f'the contents of {name}\n'.encode() * 30 for name in ('ROOT', 'ONE', 'MANY')}
    files = {'/ZZZ_LAST.BIN': data['ROOT'], '/ONE/ONLY.BIN': data['ONE'], '/MANY/ZZZ_LAST.BIN': data['MANY']}
    for i in range(80):
        files[f'/FILE_NUMBER_{i:02}.BIN'] = files[f'/MANY/FILE_NUMBER_{i:02}.BIN'] = b'x'

    def cut(with_root):
        def edit(image):
            dirs = directory_records(image)
            root = dirs[0][1]
            sizes = {}
            for at, lba, size in dirs:
                last = (lba * SECTOR + size) - SECTOR
                sizes[lba] = (size, size - SECTOR + sum(len(r) for _, r in records(image[last:last + SECTOR])))
                if with_root or lba != root:
                    set_length(image, at, sizes[lba][1])
            t.expect_eq(sorted(size > SECTOR for size, _ in sizes.values()), [False, True, True],
                        'the directories of several sectors')
            t.check(all(length % SECTOR != 0 for _, length in sizes.values()), f'lengths cut: {sizes}')
        return edit

    drives, mods = [], []
    for label, with_root in (('CUTSUBS', False), ('CUTALL', True)):
        drives.append(Drive(edited_iso(t, label, files, cut(with_root)), kind='virtio'))
        mods += [(f'fslabel({label}):{path}', f'{label} {name}')
                 for path, name in (('/zzz_last.bin', 'ROOT'), ('/one/only.bin', 'ONE'),
                                    ('/many/zzz_last.bin', 'MANY'))]
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    t.limine_files('timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x', modules=mods), tree)
    m = t.boot(drives=[Drive(t.boot_disk(tree).path, bootindex=1)] + drives)
    r = t.kernel_report(m)
    check_report_clean(t, r)
    for i, (_, what) in enumerate(mods):
        t.expect_eq(r[f'module.{i:02}.hash'], fnv1a(data[what.split()[1]]), f'{what}: the last file of the directory')


@check(ports=ALL_PORTS, tags=['fs', 'iso9660', 'hostile'])
def iso9660_directory_lengths_refused(t):
    """[intent] A directory, the root or another, is not read where its length
    is 0, or, rounded up to whole sectors, passes 64MiB or the end of the
    medium."""
    limit = 64 * 1024 * 1024
    drives, uris = [], []

    def make(label, in_root, length):
        def edit(image):
            dirs = directory_records(image)
            root = dirs[0][1]
            lba = next(lba for _, lba, _ in dirs if (lba == root) == in_root)
            for at, extent, _ in dirs:
                if extent == lba:
                    set_length(image, at, length(len(image) - lba * SECTOR))
        path = edited_iso(t, label, {'/DIR/F.BIN': b'x'}, edit)
        drives.append(Drive(path, kind='virtio'))
        uris.append(f'fslabel({label}):/dir/f.bin')
        return path

    for where, in_root in (('ROOT', True), ('SUB', False)):
        make(f'{where}ZERO', in_root, lambda left: 0)
        make(f'{where}PAST', in_root, lambda left: left + 1)
        # On a medium that holds that much, so that the limit is what refuses.
        with open(make(f'{where}HUGE', in_root, lambda left: limit + 1), 'r+b') as f:
            f.truncate(limit + 1024 * 1024)
    entries = [entry(f'E{i}', path='boot():/boot/kernel.elf', modules=[(uri, None)]) for i, uri in enumerate(uris)]
    tree = Tree({'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    t.limine_files(menu_config(entries), tree)
    m = t.boot(drives=[Drive(t.boot_disk(tree).path, bootindex=1)] + drives)
    t.wait_text(m, 'ARROWS')
    for i, uri in enumerate(uris):
        t.expect_eq(menu_boot(t, m, i)[0], f'limine: Failed to open module with path `{uri}`. Is the path correct?',
                    uri)
