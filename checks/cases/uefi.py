import re
import struct
import time

from harness.api import check
from harness import efivars
from harness.efivars import GLOBAL, LOADER, load_option, utf16z
from harness.media import HostFile, Tree
from harness.ports import UEFI_PORTS
from harness.report import Report, fnv1a
from cases._common import (boot_entry, check_report_clean, countdown_start, countdown_stopped,
                           entry, kernel_file, limine_version, screen_text, wait_panic)
from cases.menu import LIMINE_VENDOR, booted_cmdline, menu_entry, nothing_booted, tree_menu

# What only UEFI Limine does: the Boot Loader Interface (systemd.io's document,
# which carries no version; CONFIG.md for how it ranks against the config),
# efi_boot_entry, and the firmware setup and UEFI Shell keys. [intent] marks
# what only Limine's code says, such as how it derives entry identifiers.

PROBE = 'boot():/probe.efi'


def probe_file(t):
    arch = {'uefi-ia32': 'ia32', 'uefi-x86-64': 'x86_64'}.get(t.port.name, t.port.arch)
    return t.env.payload('efi', arch, 'efiprobe.efi')


def uefi_boot(t, config, variables=(), files=None, **machine):
    """Boot Limine with config from a disk holding the check executable and the
    probe, on a store with variables set; return (machine, disk)."""
    tree = Tree()
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, 'full')))
    tree.add('/probe.efi', HostFile(probe_file(t)))
    for path, data in (files or {}).items():
        tree.add(path, data)
    t.limine_files(config, tree)
    disk = t.boot_disk(tree)
    t.counter += 1
    store = efivars.store(t.env.ovmf(t.port.vars), t.path(f'vars{t.counter}.fd'), variables)
    return t.boot(disk, vars_file=store, **machine), disk


def stored(m):
    """The variables the machine's store held when it stopped."""
    m.stop()
    return efivars.read(m.workdir + '/vars.fd')


def var_data(report, name):
    value = report[f'var.{name}']
    if value == 'missing':
        return None
    return bytes.fromhex(value.split(' hex ', 1)[1])


def var_text(report, name):
    data = var_data(report, name)
    return None if data is None else data.decode('utf-16-le').rstrip('\0')


def probe_entry(level, title, commands):
    return f'{"/" * level}{title}\n    protocol: efi\n    path: {PROBE}\n    cmdline: {commands}\n'


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_bli_loader_variables(t):
    """The variables Limine sets for the OS: the ESP it ran from, when it
    started and handed over, its entries in menu order and the one booted."""
    config = ('timeout: 0\ndefault_entry: Dir/Probe\n' + menu_entry(1, 'First', 'first') + menu_entry(1, '+Dir')
              + probe_entry(2, 'Probe', f'vendor:{LOADER}') + menu_entry(1, 'Last', 'last'))
    m, disk = uefi_boot(t, config)
    r = t.kernel_report(m, begin='B EFIPROBE')
    t.expect_eq(var_text(r, 'LoaderDevicePartUUID').lower(), disk.parts[0].guid.lower(),
                '[spec] LoaderDevicePartUUID: the ESP\'s partition GUID')
    init, exec_ = var_text(r, 'LoaderTimeInitUSec'), var_text(r, 'LoaderTimeExecUSec')
    t.check(init is not None and exec_ is not None and init.isdigit() and exec_.isdigit() and int(init) <= int(exec_),
            f'[spec] LoaderTimeInitUSec {init!r} and LoaderTimeExecUSec {exec_!r}: decimal, in that order')
    entries = var_data(r, 'LoaderEntries')
    t.expect_eq(entries and entries.decode('utf-16-le').split('\0')[:-1], ['First', 'Dir.Probe', 'Last'],
                '[spec] LoaderEntries in menu order ([intent] identifiers from the entry paths)')
    t.expect_eq(var_text(r, 'LoaderEntrySelected'), 'Dir.Probe', '[spec] LoaderEntrySelected: the entry booted')
    t.expect_eq(var_text(r, 'LoaderInfo'), f'Limine {limine_version(t.env)}', '[intent] LoaderInfo')
    features = var_data(r, 'LoaderFeatures')
    t.expect_eq(features and struct.unpack('<Q', features)[0], 0b10000000001111,
                '[intent] LoaderFeatures: timeouts, entries, one-shots and menu-disabled')


def var(name, value):
    return (name, LOADER, utf16z(value))


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_bli_entry_requests(t):
    """LoaderEntryOneShot picks the entry for one boot, over default_entry,
    and is used up; LoaderEntryDefault picks it only where default_entry is
    not set, and stays."""
    for globals_, variables, expect in (
            ('timeout: 0\ndefault_entry: 1\n', [var('LoaderEntryOneShot', 'Dir.Inner-Two')], 'inner two'),
            ('timeout: 0\ndefault_entry: 1\n', [var('LoaderEntryOneShot', 'Collapsed.Hidden-Child')], 'hidden child'),
            ('timeout: 0\n', [var('LoaderEntryDefault', 'Last')], 'last'),
            ('timeout: 0\ndefault_entry: 1\n', [var('LoaderEntryDefault', 'Last')], 'first')):
        m, _ = uefi_boot(t, tree_menu(globals_), variables)
        name = variables[0][0]
        t.expect_eq(booted_cmdline(t, m), expect, f'[spec] {name} {variables[0][2]!r} with {globals_!r}')
        left = stored(m)
        if name == 'LoaderEntryOneShot':
            t.check((name, LOADER) not in left, f'[spec] {name} removed once read')
        else:
            t.check((name, LOADER) in left, f'[spec] {name} kept')


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_bli_entry_ids(t):
    """[intent] An identifier is the entry's path, with what a filename may
    not hold made a dash: a second entry of the same name is Twin#1, so
    Twin-1; names that come out alike, as A B and A-B do, number the later
    one, skipping identifiers already taken, even by a literal suffix.
    One that comes out as . or .. gets a dash. LoaderEntryDefault may hold
    an entry path instead, as an older Limine wrote it."""
    config = ('timeout: 0\ndefault_entry: 4\n' + menu_entry(1, 'Twin', 'one') + menu_entry(1, 'Twin', 'two')
              + menu_entry(1, 'A B', 'space') + probe_entry(1, 'A-B', f'vendor:{LOADER}')
              + menu_entry(1, 'A-B-2', 'literal') + menu_entry(1, 'A-B-3', 'third') + menu_entry(1, 'A!B', 'bang')
              + menu_entry(1, '.', 'dot') + menu_entry(1, '..', 'dotdot')
              + menu_entry(1, '+Dir') + menu_entry(2, 'Second', 'second'))
    m, _ = uefi_boot(t, config)
    r = t.kernel_report(m, begin='B EFIPROBE')
    entries = var_data(r, 'LoaderEntries')
    t.expect_eq(entries and entries.decode('utf-16-le').split('\0')[:-1],
                ['Twin', 'Twin-1', 'A-B', 'A-B-2', 'A-B-2-2', 'A-B-3', 'A-B-4', '.-', '..-', 'Dir.Second'],
                'LoaderEntries')
    t.expect_eq(var_text(r, 'LoaderEntrySelected'), 'A-B-2', 'LoaderEntrySelected: the entry named A-B')
    m.stop()
    config = config.replace('default_entry: 4\n', '')
    m, _ = uefi_boot(t, config, [var('LoaderEntryOneShot', 'A-B-2-2')])
    t.expect_eq(booted_cmdline(t, m), 'literal', 'the entry named A-B-2')
    m.stop()
    m, _ = uefi_boot(t, config, [var('LoaderEntryDefault', 'Dir/Second')])
    t.expect_eq(booted_cmdline(t, m), 'second', 'LoaderEntryDefault holding a path')


@check(ports=UEFI_PORTS, tags=['uefi', 'menu'])
def uefi_bli_long_entry(t):
    """[intent] An entry whose path is too long to remember still boots by
    its identifier. Neither the old choice nor a prefix of the path takes
    the place of the default on the next boot."""
    prefix = 'T' * 1023
    config = ('timeout: 0\nremember_last_entry: yes\ndefault_entry: 2\n'
              + menu_entry(1, prefix, 'prefix') + menu_entry(1, prefix + 'Z', 'complete')
              + probe_entry(1, 'Probe', f'vendor:{LOADER}'))
    m, _ = uefi_boot(t, config, [var('LoaderEntryOneShot', 'Probe')])
    r = t.kernel_report(m, begin='B EFIPROBE')
    ids = var_data(r, 'LoaderEntries').decode('utf-16-le').split('\0')[:-1]
    t.require(len(ids) == 3 and ids[0] != ids[1], 'distinct identifiers for the two long names')
    m.stop()

    last = ('LimineLastBootedEntry', LIMINE_VENDOR)
    m, disk = uefi_boot(t, config, [var('LoaderEntryOneShot', ids[1]), (*last, prefix.encode() + b'\0')])
    t.expect_eq(booted_cmdline(t, m), 'complete', 'the entry named by LoaderEntryOneShot')
    t.check(last not in stored(m), 'no incomplete or stale path remembered')
    m = t.boot(disk, vars_file=m.workdir + '/vars.fd')
    t.expect_eq(booted_cmdline(t, m), 'complete', 'the configured default after reboot')


@check(ports=UEFI_PORTS, tags=['uefi', 'config'])
def uefi_bli_many_entries(t):
    """[intent] With more entries than LoaderEntries has room for, as many
    identifiers as fit its 2048 characters are published, whole and in menu
    order, and the boot goes on."""
    from cases.config import many_entries_config
    snapshots = 3000
    config = many_entries_config(snapshots, probe_entry(1, 'Probe', f'vendor:{LOADER}'), 'timeout: 0\n')
    m, _ = uefi_boot(t, config, [var('LoaderEntryOneShot', 'Probe')])
    r = t.kernel_report(m, begin='B EFIPROBE')
    t.expect_eq(var_text(r, 'LoaderEntrySelected'), 'Probe', 'an entry beyond the end of LoaderEntries')
    data = var_data(r, 'LoaderEntries')
    t.require(data is not None, 'LoaderEntries set')
    ids = data.decode('utf-16-le').split('\0')[:-1]
    want = ['First'] + [f'Snapshots.Snapshot-{i}' for i in range(snapshots)] + ['Probe']
    t.expect_eq(ids, want[:len(ids)], 'whole identifiers, in menu order')
    used = sum(len(i) + 1 for i in ids)
    t.check(used <= 2048 < used + len(want[len(ids)]) + 1, f'as many as fit: {len(ids)}, {used} characters')


@check(ports=UEFI_PORTS, tags=['uefi', 'hostile'])
def uefi_exit_boot_services_retried(t):
    """[spec] ExitBootServices() refusing a stale map key is retried with the
    map fetched again (UEFI 2.11 section 7.4.6), here a map that has grown past
    the buffer kept for it; one that never succeeds stops the boot [intent]."""
    from cases.chainload import probe_then_limine
    from cases._common import wait_panic
    config = 'timeout: 0\n' + menu_entry(1, 'Test', 'retried')
    files = {'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))}
    m = probe_then_limine(t, 'ebsfail:1:200', config, files)
    t.expect_eq(booted_cmdline(t, m), 'retried', 'booted after one refusal')
    m.stop()
    m = probe_then_limine(t, 'ebsfail:ffffffff', config, files)
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, 'efi: Failed to exit boot services', 'refused every time')


@check(ports=['uefi-x86-64', 'uefi-aarch64', 'uefi-riscv64', 'uefi-loongarch64'],
       tags=['uefi', 'chainload', 'memory'])
def uefi_chainload_gives_back_used_memory(t):
    """Limine claims memory from the firmware as it allocates it, but for what
    x86 has below 4GiB, so that chainloading gives back only what it used, to
    firmware that may clear each page it gets back [intent]."""
    from cases.chainload import probe, probe_then_limine
    config = 'timeout: 0\n' + entry('Probe', protocol='efi', path='boot():/EFI/probe/probe.efi',
                                    cmdline='name:inner')
    m = probe_then_limine(t, 'freelog', config, {'/EFI/probe/probe.efi': probe(t)}, memory='6G')
    ch = t.kernel_channel
    m.wait_for(ch, 'K name=inner', 120)
    text = m.stream(ch).text()
    chain = text[text.find('B CHAIN-RETURN-PENDING'):text.find('K name=inner')]
    floor = 1 << 32 if t.port.is_x86 else 0
    freed = sum(int(pages, 16) * 4096 for base, pages in re.findall(r'K freepages=(\w+):(\w+):', chain)
                if int(base, 16) >= floor)
    t.check(freed < 256 << 20, f'{freed >> 20}MiB given back from {floor:#x} up, of 6GiB')


def boot_with_unmapped(t, command, what, **machine):
    """Boot an image behind the EFI probe, which runs command first, and return
    what the firmware reports of Limine until the image was done, as a list for
    each key."""
    from cases.chainload import probe, probe_then_limine
    from cases.linux import bzimage
    from cases.multiboot import mb2_kernel
    protocol, image = {
        'linux': lambda: ('linux', bzimage(t, 'default')),
        'multiboot2': lambda: ('multiboot2', HostFile(mb2_kernel(t))),
        'limine': lambda: ('limine', HostFile(kernel_file(t, 'full'))),
        'chainload': lambda: ('efi', probe(t))
    }[what]()
    config = 'timeout: 0\n' + entry('Test', protocol=protocol, path='boot():/image', cmdline='name:inner')
    m = probe_then_limine(t, command, config, {'/image': image}, **machine)
    start = m.wait_for('debugcon', 'B CHAIN-RETURN-PENDING', 60)
    end = m.wait_for('debugcon', 'E DONE', 60, start=start)
    text = m.stream('debugcon').text()
    for part in command.split():
        t.require(f'K {part.partition(":")[0]}=0' in text, f'the firmware is as {part} has it')
    m.stop()
    # What comes after the name that the image starts with is its own.
    return Report(text[start:text.index('\nB ', start, end)]).multi


@check(ports=['uefi-x86-64'], tags=['uefi', 'memory'])
def uefi_free_memory_unmapped(t):
    """Where the firmware maps no free memory, and what is allocated as not
    executable, as Hyper-V's does, Limine gets to nothing that is not mapped,
    and runs nothing there that it has not had made executable."""
    for what in ('linux', 'multiboot2', 'limine', 'chainload'):
        told = boot_with_unmapped(t, 'unmapfree', what)
        t.expect_eq(told.get('unmapped.touched', []), [], f'{what}: what Limine got to that is not mapped')


@check(ports=['uefi-x86-64'], tags=['uefi', 'memory'])
def uefi_page_tables_unmapped(t):
    """Limine gets to nothing that is not mapped where the firmware maps none
    of its page tables but the top-level one, as Hyper-V's does (UEFI 2.11
    section 2.3.4)."""
    for what in ('limine', 'chainload'):
        told = boot_with_unmapped(t, 'unmaptables', what)
        t.expect_eq(told.get('unmapped.touched', []), [], f'{what}: what Limine got to that is not mapped')


UNMAP_HIGH = 'unmap:100000000:800000000000'


@check(ports=['uefi-x86-64'], tags=['uefi', 'memory'],
       each={'what': ('linux', 'multiboot2', 'limine', 'chainload'), 'beside': ('nothing', 'unmapfree', 'unmaptables')})
def uefi_high_memory_unmapped(t, what, beside):
    """All that Limine boots works where the firmware maps nothing above 4GiB,
    also where it maps no free memory, or none of its page tables, beside."""
    commands = UNMAP_HIGH if beside == 'nothing' else f'{UNMAP_HIGH} {beside}'
    told = boot_with_unmapped(t, commands, what, memory='6G')
    t.expect_eq(told.get('unmapped.touched', []), [], 'what Limine got to that is not mapped')


@check(ports=['uefi-x86-64'], tags=['uefi', 'linux', 'memory'],
       each={'above_4gib': ('kernel', 'initrd'), 'commands': ('unmapfree', 'unmaphigh', 'unmaphigh-unmaptables')})
@check(ports=['uefi-x86-64'], tags=['uefi', 'linux', 'memory'],
       each={'above_4gib': ('kernel',), 'commands': ('unmaphigh', 'unmaphigh-unmaptables'), 'levels': (5,)})
def uefi_unmapped_64bit_linux(t, above_4gib, commands, levels=4):
    """A Linux kernel that is entered in 64-bit mode, as it or its initrd is
    above 4GiB, finds all memory mapped as writable and executable, also where
    the firmware maps little."""
    from cases.chainload import probe_then_limine
    from cases.linux import bzimage, check_page_tables, hexint, initrd_image, patched_bzimage, x86_report
    kernel, initrd = bzimage(t, 'above4g'), b'initrd'
    if above_4gib == 'initrd':
        kernel = patched_bzimage(t, {0x258: struct.pack('<Q', 0x1000000), 0x260: struct.pack('<I', 0x78000000)},
                                 'above4g')
        initrd = bytes(range(251)) * ((24 << 20) // 251)
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage',
                                    modules=[('boot():/initrd', None)])
    commands = commands.replace('unmaphigh', UNMAP_HIGH).replace('-', ' ')
    # Single pages far apart: of the types that Limine maps once boot services
    # are gone, which take more page tables than it can still add by then, and
    # of others
    kinds = (1, 2, 3, 4, 5, 6, 9, 10) * 3 + (0, 8, 11, 12, 13, 14, 0x70000000)
    pages = {(8 + i << 39) + 0x1000: kind for i, kind in enumerate(kinds)}
    commands = ' '.join([*(f'mapentry:{kind:x}:{base:x}:1:f' for base, kind in pages.items()), commands])
    m = probe_then_limine(t, ('la57 ' if levels == 5 else '') + commands, config,
                          {'/bzImage': kernel, '/initrd': initrd}, memory='6G', cpu='max' if levels == 5 else None)
    r = x86_report(t, m)
    text = m.stream('debugcon').text()
    t.expect_eq(re.findall(r'K unmapped.touched=(\S+)', text), [], 'what Limine got to that is not mapped')
    for what, address in (('kernel', 'load_address'), ('initrd', 'bp.ramdisk_image')):
        t.require((hexint(r, address) >= 1 << 32) == (what == above_4gib), f'the {what} at {r[address]}')
    t.expect_eq(hexint(r, 'ramdisk.hash'), int(fnv1a(initrd_image([(None, initrd)])), 16), 'the initrd')
    check_page_tables(t, r, levels)
    others = [base for base in r.multi.get('tables.other', []) if int(base, 16) in pages]
    t.expect_eq(others, [], 'the pages of other types that are mapped')


def read_entries(r, key):
    """The entries of page tables that the EFI probe reported, as (level,
    address, entry)."""
    entries = []
    for run in r.multi[key]:
        level, address, entry, count = (int(v, base) for v, base in zip(run.split(), (10, 16, 16, 10)))
        step = 1 << 12 + 9 * (level - 1)
        entries += [(level, address + i * step, entry + i * step) for i in range(count)]
    return entries


# Memory above 4GiB, two entries of the memory map beyond it for free memory
# that is not there, and the registers of devices
HIGH_MEMORY = 1 << 32, 6 << 30
FAR_MEMORY = 0x8000000000, 0x8080001000
FAR_DEVICES = 0xc000000000, 0xc040000000
# Single pages that the memory map also has: of all types but free memory, and
# free with these cacheability attributes
HELD_TYPES = 0xa000000000, (0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 0x70000000)
CACHEABILITY = 0xa000200000, (0x0, 0x7, 0x3, 0x1, 0x10)
# A page of unaccepted memory that it also has
UNACCEPTED_PAGE = 0xa000300000
# EFI_MEMORY_SP, which has Limine leave free memory alone
SPECIFIC_PURPOSE = 0x40000
# A PAT whose sixth entry is write-combining
WC_PAT = 'wrmsr:277:7010600070406'


@check(ports=['uefi-x86-64'], tags=['uefi', 'memory', 'paging'],
       each={'commands': ('nothing', 'unmaphigh', 'unmaphigh-wcpat', 'unmapfree', 'unmapfree-x', 'unmaphigh-unmaptables')})
@check(ports=['uefi-x86-64'], tags=['uefi', 'memory', 'paging'],
       each={'commands': ('unmaphigh', 'unmaphigh-unmaptables'), 'cpu': ('qemu64',)})
@check(ports=['uefi-x86-64'], tags=['uefi', 'memory', 'paging'],
       each={'commands': ('nothing', 'unmaphigh', 'unmaphigh-unmaptables'), 'levels': (5,)})
def uefi_page_tables(t, commands, cpu='max', levels=4):
    """Limine adds to the firmware's page tables what they lack of free and of
    unaccepted memory, by the largest pages that fit, cached as its attributes
    have it, and changes nothing that is there. An image that it starts finds
    them as Limine did, but for memory that the firmware has taken since."""
    from cases.chainload import probe, probe_then_limine
    config = 'timeout: 0.937\n' + entry('Probe', protocol='efi', path='boot():/probe.efi', cmdline='name:inner')
    entries = [(7, FAR_MEMORY[0], 0x30000, SPECIFIC_PURPOSE | 0xf),
               (7, FAR_MEMORY[0] + (0x30000 << 12), 0x50001, SPECIFIC_PURPOSE | 0x8),
               (11, FAR_DEVICES[0], 0x40000, 0x1), (7, 0xa0200000, 0x200, SPECIFIC_PURPOSE | 0xf)]
    entries += [(kind, HELD_TYPES[0] + i * 0x2000, 1, 0xf) for i, kind in enumerate(HELD_TYPES[1])]
    entries += [(7, CACHEABILITY[0] + i * 0x2000, 1, SPECIFIC_PURPOSE | attribute)
                for i, attribute in enumerate(CACHEABILITY[1])]
    entries.append((15, UNACCEPTED_PAGE, 1, 0xf))
    maps = ' '.join('mapentry:' + ':'.join(f'{field:x}' for field in fields) for fields in entries)
    probe_commands = commands.replace('nothing', '').replace('wcpat', WC_PAT).replace('unmaphigh', UNMAP_HIGH)
    probe_commands = probe_commands.replace('unmapfree-x', 'unmapfree:x').replace('-', ' ')
    m = probe_then_limine(t, f'{"la57 " if levels == 5 else ""}{maps} unmap:a0000000:a0400000 {probe_commands} '
                             'pagetables name:outer', config,
                          {'/probe.efi': probe(t)}, memory='6G', cpu=cpu, display=False)
    t.kernel_report(m)
    r = Report(m.stream(t.kernel_channel).text(), 'K unmap=0')
    maps = {tag: read_entries(r, f'pagetables.{tag}') for tag in ('before', 'menu', 'after')}
    present = {tag: {(level, address): value for level, address, value in maps[tag] if value & 1} for tag in maps}

    changed = [(place, value, present['menu'].get(place)) for place, value in present['before'].items()
               if present['menu'].get(place) != value]
    t.expect_eq(changed[:1], [], 'the first entry that Limine changed')

    added = {}
    for (level, address), value in present['menu'].items():
        step = 1 << 12 + 9 * (level - 1)
        if (level, address) not in present['before'] and (level == 1 or (level <= 3 and value & 1 << 7)):
            t.expect_eq(value & (1 << 52) - step & ~(1 << 12 if level > 1 else 0), address, 'an address of its own')
            added[address] = (address + step, level, value & (1 << 63 | 0x7f if level > 1 else 1 << 63 | 0xff))
    t.expect_eq((added.pop(0xa0000000, None), added.pop(0xa0200000, None)), (None, (0xa0400000, 2, 0x3)),
                'what is below 4GiB and no memory, and memory there')
    if UNMAP_HIGH in probe_commands:
        largest = 3 if cpu == 'max' else 2
        size = 1 << 12 + 9 * (largest - 1)
        for base, top in (HIGH_MEMORY, FAR_MEMORY):
            while base < top:
                end, level, flags = added.get(base, (0, 0, 0))
                t.require((level, flags) == ((largest if base + size <= top else 1), 0x3),
                          f'memory at {base:#x} by an entry of level {level} with {flags:#x}')
                base = end

        def flags_of_pages(base, count):
            return [added.get(base + i * 0x2000, (0, 0, None))[2] for i in range(count)]

        t.expect_eq(flags_of_pages(HELD_TYPES[0], 15), [None] * 15, 'what is not free')
        t.expect_eq(flags_of_pages(UNACCEPTED_PAGE, 1), [0x3], 'unaccepted memory')
        # Write-back, write-through, write-combining if the PAT has it, and
        # uncacheable
        t.expect_eq(flags_of_pages(CACHEABILITY[0], 5),
                    [0x3, 0xb, 0x8b if 'wcpat' in commands else 0x1b, 0x1b, None], 'memory by its cacheability')
    t.expect_eq([hex(a) for a in added if FAR_DEVICES[0] <= a < FAR_DEVICES[1]], [], 'devices mapped above 4GiB')
    if commands == 'nothing':
        t.expect_eq([hex(a) for a in added], [], 'what the firmware lacks nothing of')

    # What stays in use of the tables that Limine added is not given back.
    page = r.hex('pagetables.page')
    t.require(r['pagetables.checked'] == '0' and page != 0, "a page of the firmware's above 4GiB")
    t.expect_eq(r.multi.get('pagetables.free', []), [], 'page tables in free memory')
    leaves = {address: (address + (1 << 12 + 9 * (level - 1)), value) for (level, address), value in present['after'].items()
              if level == 1 or (level <= 3 and value & 1 << 7)}
    if 'unmap' in commands:
        t.require(any(base <= page < top for base, (top, _) in leaves.items()), "the firmware's page is mapped")

    # This firmware maps what is allocated by itself, in one case just as
    # Limine does.
    if commands == 'unmapfree-x':
        return
    left = [hex(base) for base, (top, value) in leaves.items()
            if base not in {address for _, address in present['before']} and not value >> 63
            and not base <= page < top
            and (base >= 1 << 32 or 'unmaptables' not in commands)]
    t.expect_eq(left[:1], [], 'the first page that Limine left mapped for no reason')
    if 'unmapfree' not in commands and 'unmaptables' not in commands:
        t.expect_eq([place for place in present['before'] if place not in present['after']], [], 'entries that are gone')


@check(ports=['uefi-x86-64'], tags=['uefi', 'chainload', 'memory', 'paging'], each={'limines': (1, 2)})
def uefi_page_tables_in_use(t, limines):
    """A page table of Limine's that the firmware has come to use is the
    firmware's when Limine starts an image, also another Limine: it leads to no
    table that was given back, and maps nothing for Limine any more."""
    from cases.chainload import probe, probe_then_limine
    second = f'/EFI/second/{t.port.efi_name}'
    config = 'timeout: 0.937\n' + entry('Next', protocol='efi', cmdline='name:inner',
                                        path='boot():/probe.efi' if limines == 1 else f'boot():{second}')
    m = probe_then_limine(t, f'mapentry:0:150001000:1 {UNMAP_HIGH} unmapfree pagetables name:outer', config, {
        '/probe.efi': probe(t),
        second: HostFile(t.env.bin(t.port.efi_name)),
        '/EFI/second/limine.conf': 'timeout: 0\n' + entry('Probe', protocol='efi', cmdline='name:inner',
                                                               path='boot():/probe.efi')
    }, memory='6G')
    t.kernel_report(m)
    r = Report(m.stream(t.kernel_channel).text(), 'K unmap=0')
    t.expect_eq(r.multi['pagetables.checked'], ['0'] * limines, 'the images that were loaded')
    t.require(r['pagetables.page'] != '0', "a page of the firmware's above 4GiB")
    t.expect_eq(r.multi.get('pagetables.free', []), [], 'page tables in free memory')

    # The firmware has only mapped more there as not executable.
    left = [(level, hex(address)) for level, address, value in read_entries(r, 'pagetables.after')
            if address >= 1 << 32 and value & 1 and (level == 1 or value & 1 << 7) and not value >> 63]
    t.expect_eq(left[:1], [], 'the first entry that Limine left')


@check(ports=['uefi-x86-64'], tags=['uefi', 'chainload', 'memory'])
def uefi_page_tables_after_failed_boot(t):
    """Limine still knows what it has added to the firmware's page tables after
    a boot that failed and led back to the menu, which gives back what was
    allocated since it was there first. As many entries as added here fill
    Limine's list of them before it has to grow."""
    from cases.chainload import probe, probe_then_limine
    base = 0x90000000
    config = ('timeout: no\n' + entry('Broken', path='boot():/nothing.elf')
              + entry('Probe', protocol='efi', path='boot():/probe.efi', cmdline='name:inner'))
    m = probe_then_limine(t, f'unmap:{base:x}:{base + 384 * (2 << 20):x}', config, {'/probe.efi': probe(t)})
    t.wait_text(m, 'ARROWS')
    m.press('ret')
    wait_panic(t, m)
    m.press('ret')
    t.wait_text(m, 'ARROWS')
    m.press('down')
    m.press('ret')
    m.wait_for('debugcon', 'K name=inner', 60)


@check(ports=['uefi-x86-64'], tags=['uefi', 'memory'], each={'beside': ('nothing', 'unmaptables')})
def uefi_iommu_unmapped(t, beside):
    """The registers of an IOMMU above 4GiB, where the firmware maps nothing,
    are mapped before Limine gets to them."""
    commands = f'{UNMAP_HIGH} iommuat:8000000000' + ('' if beside == 'nothing' else f' {beside}')
    boot_with_unmapped(t, commands, 'multiboot2', extra=['-device', 'intel-iommu'])


@check(ports=['uefi-x86-64'], tags=['uefi', 'memory'])
def uefi_io_apic_unmapped(t):
    """The registers of an I/O APIC that the firmware does not map are mapped
    before Limine gets to them."""
    boot_with_unmapped(t, 'unmap:fec00000:fec01000', 'limine')


@check(ports=['uefi-x86-64'], tags=['uefi', 'linux', 'memory'])
def uefi_local_apic_unmapped(t):
    """The registers of the local APIC, which firmware that uses its x2APIC mode
    need not map, are mapped before Limine takes it out of that mode for
    Linux."""
    from cases.chainload import probe_then_limine
    from cases.linux import bzimage, hexint, x86_report
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, 'wrmsr:1b:fee00d00 unmap:fee00000:fee01000', config, {'/bzImage': bzimage(t)}, cpu='max')
    r = x86_report(t, m)
    t.require('K unmap=0' in m.stream('debugcon').text(), 'the firmware maps nothing there')
    t.expect_eq(hexint(r, 'apic_base'), 0xfee00900, 'IA32_APIC_BASE')


@check(ports=UEFI_PORTS, tags=['uefi', 'chainload', 'memory'])
def uefi_chainload_frees_only_claimed(t):
    """Before chainloading, Limine frees no memory it never allocated, which
    firmware answers with EFI_NOT_FOUND (UEFI 2.11 section 7.2.2) [spec], here
    the EFI probe's FreePages(): not what lies above 4GiB either, which IA-32
    uses without being able to claim it."""
    from cases.chainload import probe, probe_then_limine
    config = 'timeout: 0\n' + entry('Probe', protocol='efi', path='boot():/EFI/probe/probe.efi',
                                    cmdline='name:inner')
    m = probe_then_limine(t, 'freestrict', config, {'/EFI/probe/probe.efi': probe(t)}, memory='5G')
    m.wait_for(t.kernel_channel, 'K name=inner', 60)
    refused = re.findall(r'K freerefused=(\S+)', m.stream(t.kernel_channel).text())
    t.expect_eq(refused, [], 'frees of memory never allocated')


@check(ports=['uefi-aarch64', 'uefi-riscv64', 'uefi-loongarch64'], tags=['uefi', 'memory'])
def uefi_firmware_allocations_left(t):
    """Limine leaves the firmware what it allocates while Limine runs, whether
    it then refuses Limine a claim there, which Limine allocates around, or it
    lies where Limine claimed nothing: the executable finds it as the firmware
    typed it, here ACPI reclaimable [intent]."""
    from cases.chainload import probe_then_limine
    files = {'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))}
    config = 'timeout: 0\n' + menu_entry(1, 'Test', 'taken')
    m = probe_then_limine(t, 'takeover:4 lateacpi', config, files)
    t.expect_eq(booted_cmdline(t, m), 'taken', 'booted')
    text = m.stream(t.kernel_channel).text()
    memmap = [(int(base, 16), int(length, 16), kind) for base, length, kind in
              (v.split() for v in t.kernel_report(m).indexed('memmap'))]
    for key, what in (('taken', 'refused to a claim'), ('late', 'never claimed')):
        found = re.findall(rf'K {key}=(\w+):(\w+)', text)
        held = [(int(base, 16), int(pages, 16) * 4096) for base, pages in found]
        t.require(held != [], f'the firmware allocated memory Limine {what}')
        for base, length in held:
            t.check(any(kind == 'acpi_reclaimable' and e_base <= base and base + length <= e_base + e_length
                        for e_base, e_length, kind in memmap),
                    f'{what}: {base:#x} to {base + length:#x} reported as ACPI reclaimable: {memmap}')


def countdown_shown(t, m):
    scr = t.wait_text(m, 'ARROWS')
    time.sleep(1.5 * t.port.timeout_scale)
    return 'Booting automatically' in screen_text(t.screen(m)), scr


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_bli_timeout_requests(t):
    """LoaderConfigTimeoutOneShot overrides timeout for one boot, 0 meaning
    no timeout at all, and is used up; LoaderConfigTimeout applies only where
    timeout is not set: menu-force shows the menu without a timeout, 0 and
    menu-disabled boot the default entry without one."""
    m, _ = uefi_boot(t, tree_menu('timeout: 0\n'), [var('LoaderConfigTimeoutOneShot', '0')])
    shown, _ = countdown_shown(t, m)
    t.check(not shown and nothing_booted(t, m, 4), '[spec] one-shot 0: the menu with no timeout')
    t.check(('LoaderConfigTimeoutOneShot', LOADER) not in stored(m), '[spec] the one-shot removed once read')

    m, _ = uefi_boot(t, tree_menu('timeout: 0\nserial: yes\n'), [var('LoaderConfigTimeoutOneShot', '7')])
    t.expect_eq(countdown_start(t, m), '7', '[spec] one-shot 7 over timeout: 0')
    m.stop()

    m, _ = uefi_boot(t, tree_menu('serial: yes\n'), [var('LoaderConfigTimeout', '3')])
    t.expect_eq(countdown_start(t, m), '3', '[spec] LoaderConfigTimeout 3 where timeout is not set')
    m.stop()

    m, _ = uefi_boot(t, tree_menu(''), [var('LoaderConfigTimeout', 'menu-force')])
    shown, _ = countdown_shown(t, m)
    t.check(not shown and nothing_booted(t, m, 4), '[spec] menu-force: the menu with no timeout')
    m.stop()

    m, _ = uefi_boot(t, tree_menu('timeout: 0\n'), [var('LoaderConfigTimeout', 'menu-force')])
    t.expect_eq(booted_cmdline(t, m), 'first', '[spec] timeout: 0 set in the config wins over LoaderConfigTimeout')
    m.stop()

    for value in ('0', 'menu-disabled'):
        m, _ = uefi_boot(t, tree_menu(''), [var('LoaderConfigTimeout', value)])
        shown = False
        while 'E DONE' not in m.stream(t.kernel_channel).text() and not m.exited():
            shown = shown or 'ARROWS' in screen_text(t.screen(m, 'poll'))
            time.sleep(0.3)
        t.expect_eq(booted_cmdline(t, m), 'first', f'[spec] LoaderConfigTimeout {value}: the default entry booted')
        t.check(not shown, f'[spec] LoaderConfigTimeout {value}: without the menu shown')
        m.stop()


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_efi_boot_entry(t):
    """efi_boot_entry reboots into the firmware boot option whose description
    is entry, [intent] matched regardless of case; [intent] it panics when
    there is no such option or no entry option."""
    option = load_option('Probe Boot Entry', '\\probe.efi', utf16z('name:bootnext'))
    limine = load_option('Limine', '\\EFI\\BOOT\\' + t.port.efi_name)
    config = 'timeout: 0\n/Next\n    protocol: efi_boot_entry\n    entry: probe boot ENTRY\n'
    # Limine's own option first: the probe's, which the firmware's
    # expansion ties to the same disk, would otherwise run first.
    m, _ = uefi_boot(t, config, [('Boot0001', GLOBAL, limine), ('Boot0042', GLOBAL, option),
                                 ('BootOrder', GLOBAL, struct.pack('<HH', 0x1, 0x42))], no_reboot=False)
    m.wait_for(t.kernel_channel, 'K name=bootnext', 120)
    # The events that came in meanwhile are read with the next reply.
    m.qmp.cmd('query-status')
    t.check(any(e['event'] == 'RESET' for e in m.qmp.events), 'the probe started after a reboot, not instead of Limine')
    m.stop()
    for entry_line, message in (('    entry: Nope\n', "efi_boot_entry: Failed to find boot entry 'Nope'"),
                                ('', 'efi_boot_entry: No entry specified')):
        m, _ = uefi_boot(t, 'timeout: 0\n/Next\n    protocol: efi_boot_entry\n' + entry_line)
        msg, _ = wait_panic(t, m)
        t.expect_eq(msg, message, '[intent] panic')
        m.stop()


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_firmware_setup_key(t):
    """S reboots into the firmware's own interface [intent]: edk2, asked to,
    shows its boot manager menu or its front page."""
    m, _ = uefi_boot(t, tree_menu(), no_reboot=False)
    text = screen_text(t.wait_text(m, 'ARROWS'))
    t.check('S Firmware Setup' in text, '[intent] the key offered')
    m.press('s')
    t.wait_screen(m, lambda s: any(ui in screen_text(s) for ui in ('Please select boot device', 'Boot Manager')),
                  90, desc="the firmware's interface", firmware=True)


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_shell_key(t):
    """With a UEFI Shell at the root of the boot volume U boots it [intent];
    without one the key is not offered."""
    m, _ = uefi_boot(t, tree_menu())
    t.check('UEFI Shell' not in screen_text(t.wait_text(m, 'ARROWS')), '[intent] not offered without a shell')
    m.stop()
    # The probe stands in for the shell, and with no arguments reads its
    # commands from the volume's root.
    m, _ = uefi_boot(t, tree_menu(), files={'/' + t.port.shell_name.upper(): HostFile(probe_file(t)),
                                            '/efiprobe.cmd': b'name:fakeshell'})
    t.check('U UEFI Shell' in screen_text(t.wait_text(m, 'ARROWS')), '[intent] offered, found regardless of case')
    m.press('u')
    m.wait_for(t.kernel_channel, 'K name=fakeshell', 60)


@check(ports=UEFI_PORTS, tags=['uefi', 'acpi'])
def uefi_firmware_logo(t):
    """firmware_logo: yes clears the BGRT's displayed bit, for the OS to draw
    the logo again, and centres the logo for the resolution the kernel gets;
    without it the table is left as the firmware made it (CONFIG.md), as it
    is for a kernel whose screen Limine keeps, one asking for the terminal's
    parameters [intent]. The table's checksum stays right [spec: ACPI 6.6
    5.2.23]."""
    for logo, variant, resolution, restored in ((False, 'noflanterm', None, False),
                                                (True, 'noflanterm', None, True),
                                                (True, 'noflanterm', '800x600', True),
                                                (True, 'full', None, False)):
        what = f'firmware_logo {logo}, {variant}, resolution {resolution}'
        config = 'timeout: 0\n' + ('firmware_logo: yes\n' if logo else '') + entry(
            'Test', path='boot():/boot/kernel.elf', cmdline='x', extra=f'resolution: {resolution}' if resolution else '')
        m, _ = boot_entry(t, config, kernel_variant=variant)
        r = t.kernel_report(m)
        check_report_clean(t, r)
        t.require(r['bgrt.status'] != 'none', 'the firmware made a BGRT')
        t.expect_eq(int(r['bgrt.status']) & 1, int(not restored), f'{what}: the displayed bit')
        t.expect_eq(r['bgrt.checksum_ok'], '1', f'{what}: the checksum')
        if restored:
            fb_w, fb_h = (int(x) for x in r['framebuffer.0'].split()[0].split('x')[:2])
            if resolution:
                t.expect_eq(f'{fb_w}x{fb_h}', resolution, f'{what}: the resolution')
            img_w, img_h = (int(x) for x in r['bgrt.image'].split())
            t.expect_eq(tuple(int(x) for x in r['bgrt.offset'].split()), ((fb_w - img_w) // 2, (fb_h - img_h) // 2),
                        f'{what}: centred in {fb_w}x{fb_h}')
        m.stop()


@check(ports=UEFI_PORTS, tags=['uefi', 'hostile'])
def uefi_watchdog_not_disabled(t):
    """Firmware that will not disable its watchdog, here made so by the EFI
    probe that starts Limine, has Limine warn and go on [intent]."""
    from cases.chainload import probe_then_limine
    m = probe_then_limine(t, 'name:wd wdfail', 'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf',
                                                                       cmdline='x'),
                          {'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    r = t.kernel_report(m)
    check_report_clean(t, r)
    # The fallback terminal can place each character with a cursor move.
    serial = re.sub(r'\x1b\[[0-9;?]*[A-Za-z]', '', m.stream('serial').text())
    t.check('WARNING: Failed to disable watchdog timer!' in serial, 'the warning')


@check(ports=UEFI_PORTS, tags=['uefi', 'console', 'term'])
def uefi_console_reset(t):
    """Where Limine goes back from a graphical terminal, here one too small for
    the menu, to the firmware's console, it resets that [intent], without
    asking for the extended verification that may take long (UEFI 2.11 section
    12.4.2) [user]."""
    from cases.chainload import probe_then_limine
    m = probe_then_limine(t, 'resetlog', 'timeout: no\nterm_font_scale: 4x4\n' + menu_entry(1, 'Only', 'x'))
    t.wait_text(m, 'ARROWS', firmware=True)
    resets = re.findall(r'K conout_reset=(\d)', m.stream(t.kernel_channel).text())
    t.expect_eq(resets, ['0'], 'the resets, and whether each asked for the verification')


def console_input_menu(t, *modes, timeout='no', fail_timer=False):
    from cases.chainload import probe_then_limine
    files = {'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))}
    config = (f'timeout: {timeout}\nmouse: no\n' + menu_entry(1, 'First', 'first')
              + menu_entry(1, 'Second', 'second'))
    commands = ' '.join(f'badconin:{mode}' for mode in modes)
    if fail_timer:
        commands = f'settimerfail {commands}'.rstrip()
    m = probe_then_limine(t, commands, config, files)
    m.wait_for(t.kernel_channel, 'K chain.load=0', 60)
    lines = m.stream(t.kernel_channel).text().splitlines()
    for mode in modes:
        t.require(f'K badconin.{mode}=0' in lines, f'{mode}: probe set up console input')
    return m


@check(ports=UEFI_PORTS, tags=['uefi', 'hostile'])
def uefi_console_input_quirks(t):
    """Keyboard input still works when firmware leaves the standard console-in
    handle disconnected from hardware keyboards, breaks SimpleTextInputEx, or
    leaves a spurious always-signalled handle around [intent]."""
    from cases.menu import type_in, wait_cursor, wait_menu
    m = console_input_menu(t, 'dead', timeout=30)
    t.wait_text(m, 'Booting automatically in')
    m.press('down')
    t.wait_screen(m, lambda s: 'Booting automatically' not in screen_text(s), desc='timer gone')
    t.check(countdown_stopped(t, m) and nothing_booted(t, m, 0), 'first key stops the countdown')
    m.press('ret')
    t.expect_eq(booted_cmdline(t, m), 'second', 'dead ConIn: first key also moves the selection')
    m.stop()

    for modes in (('null',), ('shared',), ('dead', 'sticky')):
        m = console_input_menu(t, *modes)
        wait_menu(t, m)
        m.press('down', 'ret')
        t.expect_eq(booted_cmdline(t, m), 'second', f'{modes}: key navigation works')
        m.stop()

    m = console_input_menu(t, 'dead')
    wait_menu(t, m)
    m.press('down', 'e')
    t.wait_text(m, 'cmdline: second')
    m.press('down', 'down', 'end')
    wait_cursor(t, m, 'cmdline: second')
    type_in(t, m, 'ok', 'cmdline: second')
    t.wait_text(m, 'cmdline: secondok')
    m.press('f10')
    t.expect_eq(booted_cmdline(t, m), 'secondok',
                'dead ConIn: editor typing produces single exact keys')
    m.stop()


@check(ports=UEFI_PORTS, tags=['uefi', 'hostile'])
def uefi_console_input_countdown(t):
    """Repeated wakeups with no key, a zero key, or no key after a single
    ignored F3 must let the countdown expire [intent]."""
    for mode in ('sticky', 'empty', 'f3'):
        m = console_input_menu(t, mode, timeout=2)
        t.expect_eq(booted_cmdline(t, m, timeout=20), 'first', f'{mode}: default entry booted')
        t.check('K badconin.read=1' in m.stream(t.kernel_channel).text(), f'{mode}: Ex read')
        m.stop()


@check(ports=UEFI_PORTS, tags=['uefi', 'hostile'])
def uefi_console_input_fallback(t):
    """Only SimpleTextInput offers the second entry's hotkey. Ex shares its
    event across handles, consumes its sole signal, has an invalid event,
    or never signals its own event [intent]."""
    # A second tick would enumerate the handles again and could hide the
    # loss of a source when rebuilding the event list.
    for mode in ('split', 'once', 'unsupported', 'invalid', 'silent'):
        m = console_input_menu(t, mode, timeout=1)
        t.expect_eq(booted_cmdline(t, m, timeout=20), 'second', f'{mode}: Simple supplied key 2')
        read_ex = 'K badconin.read=1' in m.stream(t.kernel_channel).text()
        t.expect_eq(read_ex, mode not in ('invalid', 'silent'), f'{mode}: Ex read on signal')
        m.stop()


@check(ports=UEFI_PORTS, tags=['uefi', 'hostile'])
def uefi_console_input_late_key(t):
    """An input device whose event fires four times in a row without a key is
    heard again when it has one, in a menu that waits without a timeout
    [user]."""
    m = console_input_menu(t, 'late')
    t.expect_eq(booted_cmdline(t, m, timeout=20), 'second', 'the key 2 taken')


@check(ports=UEFI_PORTS, tags=['uefi'])
def uefi_console_input_key_after_esc(t):
    """A key that follows Esc at once, without continuing an escape sequence,
    counts as that key [user]."""
    m = console_input_menu(t, 'esc')
    t.expect_eq(booted_cmdline(t, m, timeout=20), 'second', 'the key 2 taken')


@check(ports=UEFI_PORTS, tags=['uefi', 'hostile'])
def uefi_console_input_timer(t):
    """If SetTimer fails, the menu still responds to input and the default
    entry still boots in the absence of input [intent]."""
    for modes, expected in ((('once',), 'second'), ((), 'first')):
        m = console_input_menu(t, *modes, timeout='0.937', fail_timer=True)
        m.wait_for(t.kernel_channel, 'K settimerfail=1', 60)
        t.expect_eq(booted_cmdline(t, m, timeout=20), expected, 'menu with no timer')
        m.stop()


def boot_fbmap(t, commands='', **machine):
    """Boot Limine's menu and then an EFI image, the EFI probe reporting how
    the framebuffer is mapped before, during, and after the menu, once it has
    run commands."""
    from cases.chainload import probe, probe_then_limine
    config = 'timeout: 0.937\n' + entry('Probe', protocol='efi', path='boot():/probe.efi',
                                    cmdline='name:inner fbmap:after')
    return probe_then_limine(t, f'{commands} name:outer fbmap:before fbmap:menu', config,
                             {'/probe.efi': probe(t)}, **machine)


# The bits of a page table entry that can mark private or shared memory, all
# above the memory here, and those of permissions: present, writable, user, and
# execute-disable (Intel SDM 325462-093 Vol. 3A, Tables 5-15 to 5-20)
FBMAP_MARKS = 0xfff << 40
FBMAP_PERMISSIONS = 1 << 0 | 1 << 1 | 1 << 2 | 1 << 63
MEMORY_TYPE_WC = 1


def memory_type(pat, level, entry):
    """What a leaf entry picks from the PAT (Intel SDM 325462-093 Vol. 3A,
    14.12.3)."""
    index = (entry >> 3 & 3) | (entry >> (7 if level == 1 else 12) & 1) << 2
    return pat >> 8 * index & 0xff


def read_fbmap(t, m):
    """How the framebuffer was mapped each time that boot_fbmap() told of, as
    lists of (level, address, entry), and the PATs."""
    t.kernel_report(m)
    r = Report(m.stream(t.kernel_channel).text(), 'K name=outer')
    tags = ('before', 'menu', 'after')
    return r, {tag: read_entries(r, f'fbmap.{tag}') for tag in tags}, {tag: r.hex(f'fbmap.{tag}.pat') for tag in tags}


def check_fbmap(t, m, what, tables_mark=0, fb_mark=0):
    """Limine's menu has all of the framebuffer mapped write-combining, by page
    tables and pages with the marks given, and nothing around it changed, and
    all is put back before the image starts."""
    r, maps, pats = read_fbmap(t, m)
    base, size = (int(v, 16) for v in r['fbmap.menu.fb'].split())

    def leaves(tag):
        """(address, size, memory type, marks, permissions, physical address)
        of each page."""
        for level, address, entry in maps[tag]:
            if level == 1 or (level <= 3 and entry & 1 << 7):
                step = 1 << 12 + 9 * (level - 1)
                yield (address, step, memory_type(pats[tag], level, entry), entry & FBMAP_MARKS,
                       entry & FBMAP_PERMISSIONS, entry & (1 << 40) - step)

    old = list(leaves('before'))
    mapped = 0
    for address, step, kind, marks, permissions, physical in leaves('menu'):
        page = f'{what}: page {address:#x} of {step:#x}'
        t.expect_eq(physical, address, f'{page}: physical address')
        if base <= address < base + size:
            mapped += step
            t.expect_eq((kind, marks), (MEMORY_TYPE_WC, fb_mark), f'{page}, framebuffer: memory type and marks')
        else:
            expected = next(page[2:5] for page in old if page[0] <= address < page[0] + page[1])
            t.expect_eq((kind, marks, permissions), expected, f'{page}, around it: type, marks, and permissions')
    t.check(mapped >= size, f'{what}: {mapped:#x} bytes of the framebuffer mapped, of {size:#x}')
    # A page that is in the framebuffer only in part has to be split.
    end = base + (size + 0xfff & ~0xfff)
    split = any(address < base < address + step or address < end < address + step
                for address, step, *_ in old)
    added = [entry & FBMAP_MARKS for level, address, entry in set(maps['menu']) - set(maps['before'])
             if level > 3 or (level > 1 and not entry & 1 << 7)]
    t.expect_eq(set(added), {tables_mark} if split else set(), f'{what}: marks of the page tables added')
    t.expect_eq((pats['after'], maps['after']), (pats['before'], maps['before']),
                f'{what}: the PAT and the entries, as before Limine')


@check(ports=['uefi-x86-64'], tags=['uefi', 'gterm', 'gop'])
def uefi_framebuffer_write_combining(t):
    """The menu's framebuffer is write-combining, through page table entries
    and a PAT that are put back before anything else runs [intent]."""
    check_fbmap(t, boot_fbmap(t), 'menu')


@check(ports=['uefi-x86-64'], tags=['uefi', 'gterm', 'gop'])
def uefi_framebuffer_tables_unmapped(t):
    """That is so on firmware that maps none of its page tables but the top-level
    one."""
    m = boot_fbmap(t, 'unmaptables')
    check_fbmap(t, m, 'menu')
    touched = re.findall(r'K unmapped.touched=(\S+)', m.stream(t.kernel_channel).text())
    t.expect_eq(touched, [], 'what Limine got to that is not mapped')
