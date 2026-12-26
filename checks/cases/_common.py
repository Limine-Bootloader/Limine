import re
import subprocess
import time

from harness import screen as screen_mod
from harness import vt as vt_mod
from harness.api import SETTLE_INTERVAL, payload_arch
from harness.media import HostFile, Tree
from harness.ports import qemu_takes
from harness.report import fnv1a, unescape

FIRMWARE_TYPE = {'bios': 0, 'uefi-ia32': 1}


def firmware_type(port):
    return FIRMWARE_TYPE.get(port.name, 2)


def kernel_file(t, variant='full'):
    return t.env.payload('limine', payload_arch(t.port), variant + '.elf')


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def limine_version(env):
    out = subprocess.run([env.bin('limine'), '--version'], stdout=subprocess.PIPE).stdout.decode()
    m = re.search(r'Limine (\S+)', out)
    return m.group(1) if m else out.strip()


def entry(title, protocol='limine', path=None, cmdline=None, modules=(), extra='', indent='    '):
    """One menu entry as config text. modules: (path, string or None) pairs."""
    lines = [f'/{title}', f'{indent}protocol: {protocol}']
    if path is not None:
        lines.append(f'{indent}path: {path}')
    if cmdline is not None:
        lines.append(f'{indent}cmdline: {cmdline}')
    for mpath, mstring in modules:
        lines.append(f'{indent}module_path: {mpath}')
        if mstring is not None:
            lines.append(f'{indent}module_string: {mstring}')
    for line in extra.strip('\n').split('\n'):
        if line:
            lines.append(indent + line.strip())
    return '\n'.join(lines) + '\n'


def boot_kernel(t, variant='full', config_globals='timeout: 0\n', entry_text=None, files=None,
                cmdline='hello world', modules=None, smp=1, memory=None, timeout=90, disk_kwargs=None,
                machine_kwargs=None):
    """Boot a Limine protocol check executable from a disk and return
    (report, machine, disk)."""
    tree = Tree()
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, variant)))
    if modules is None:
        modules = [('/boot/mod1.bin', b'first module contents\n' * 100, 'first module')]
    mod_entries = []
    for mpath, data, mstring in modules:
        if data is not None:
            tree.add(mpath, data)
        mod_entries.append((f'boot():{mpath}', mstring))
    for path, data in (files or {}).items():
        tree.add(path, data)
    if entry_text is None:
        entry_text = entry('Test', path='boot():/boot/kernel.elf', cmdline=cmdline, modules=mod_entries)
    config = config_globals + entry_text
    t.limine_files(config, tree)
    disk = t.boot_disk(tree, **(disk_kwargs or {}))
    m = t.boot(disk, smp=smp, memory=memory, **(machine_kwargs or {}))
    report = t.kernel_report(m, timeout=timeout)
    return report, m, disk


def check_report_clean(t, report):
    """The payload's own specification checks all passed and it finished."""
    t.require(report.done is not None, 'payload did not finish its report')
    t.check(not report.failures, 'payload checks failed:\n  ' + '\n  '.join(report.failures))


def check_file(t, report, prefix, *, path, data, string, partition=1, disk=None, media_type=0):
    """A limine_file as the protocol describes it, against what is on disk."""
    t.expect_eq(unescape(report[prefix + '.path']), path, prefix + '.path')
    t.expect_eq(unescape(report[prefix + '.string']), string, prefix + '.string')
    t.expect_eq(report.int(prefix + '.size'), len(data), prefix + '.size')
    t.expect_eq(report[prefix + '.hash'], fnv1a(data), prefix + '.hash (contents)')
    t.expect_eq(report.int(prefix + '.media_type'), media_type, prefix + '.media_type')
    t.expect_eq(report.int(prefix + '.partition_index'), partition, prefix + '.partition_index')
    if disk is not None:
        if disk.scheme == 'gpt':
            t.expect_eq(report[prefix + '.gpt_disk_uuid'].lower(), disk.disk_guid.lower(),
                        prefix + '.gpt_disk_uuid')
            if partition != 0:
                t.expect_eq(report[prefix + '.gpt_part_uuid'].lower(),
                            disk.parts[partition - 1].guid.lower(), prefix + '.gpt_part_uuid')
        else:
            t.expect_eq(report[prefix + '.gpt_disk_uuid'], '00000000-0000-0000-0000-000000000000',
                        prefix + '.gpt_disk_uuid')
            t.expect_eq(report[prefix + '.gpt_part_uuid'], '00000000-0000-0000-0000-000000000000',
                        prefix + '.gpt_part_uuid')
        if disk.scheme == 'mbr':
            t.expect_eq(report.hex(prefix + '.mbr_disk_id'), disk.mbr_id, prefix + '.mbr_disk_id')


def descriptor(raw):
    """A GDT segment descriptor's fields (Intel SDM 325462-093 vol. 3A,
    figure 3-8)."""
    limit = (raw & 0xffff) | ((raw >> 48) & 0xf) << 16
    flags = (raw >> 52) & 0xf
    if flags & 8:
        limit = (limit << 12) | 0xfff
    access = (raw >> 40) & 0xff
    return {'base': ((raw >> 16) & 0xffffff) | ((raw >> 56) & 0xff) << 24, 'limit': limit,
            'present': access >> 7, 's': (access >> 4) & 1, 'type': access & 0xf, 'l': (flags >> 1) & 1,
            'db': (flags >> 2) & 1}


def screen_text(scr):
    """A decoded screen as one string, rows joined without their padding."""
    return '\n'.join(line.rstrip() for line in scr.lines())


PANIC_ENDINGS = ('Press a key to return to ', 'Press CTRL+ALT+DEL to reboot.', 'System halted.')
# The size UEFI Limine's fallback terminal gives the firmware's console.
FALLBACK_COLS = 80


def panic_message(scr, width=None):
    """The message of a panic shown in full on scr, or None. A message filling
    its row (the first width columns, if given) carries on in the next."""
    width = width or scr.cols
    rows = [row[:width] for row in scr.lines()]
    y = next((i for i, row in enumerate(rows) if 'PANIC: ' in row), None)
    if y is None or not any(e in row for row in rows[y + 1:] for e in PANIC_ENDINGS):
        return None
    msg = rows[y][rows[y].index('PANIC: ') + 7:]
    # A row wrapped at a space ends in it, one column short once stripped.
    while y + 1 < len(rows) and (len(rows[y].rstrip()) == width
                                 or (len(rows[y].rstrip()) == width - 1 and continues(rows[y + 1]))):
        y += 1
        msg += rows[y]
    return msg.rstrip()


def continues(row):
    """Whether a row below a panic message can be more of it."""
    return bool(row.strip()) and not row.startswith('Stacktrace:') and not any(e in row for e in PANIC_ENDINGS)


def shown_panic(t, m, **decode):
    """(message, decoded screen) of the panic a screenshot shows, the message
    None where it shows none. Before it has a terminal of its own, UEFI Limine
    prints through the firmware's console."""
    scr = None
    try:
        img = m.screendump('poll')
        scr = t.decode(m, img, **decode)
    except Exception:
        img = None
    msg = panic_message(scr) if scr is not None else None
    if msg is None and img is not None and t.port.is_uefi:
        fw = screen_mod.decode_efi_console(img, m.firmware)
        fw_msg = panic_message(fw, FALLBACK_COLS)
        if fw_msg is not None:
            return fw_msg, fw
    return msg, scr


def wait_panic(t, m, timeout=60, **decode):
    """Wait for a panic; return (message, decoded screen)."""
    deadline = time.monotonic() + timeout * t.port.timeout_scale
    while True:
        msg, scr = shown_panic(t, m, **decode)
        if msg is not None:
            # One taken while the screen is redrawn can hold rows half drawn,
            # so the message counts once the next screenshot shows it the same.
            time.sleep(SETTLE_INTERVAL)
            again, again_scr = shown_panic(t, m, **decode)
            if again == msg:
                m.keys_taken()
                return again, again_scr
        ended = m.ended()
        if ended is not None or time.monotonic() > deadline:
            t.fail(f'no panic ({ended or "timed out"}); screen:\n'
                   + (screen_text(scr) if scr is not None else '(none)'))
        time.sleep(0.5)


def entry_selected(scr, name):
    """Whether the menu shows the entry name selected: in reverse video
    [intent], its name on other than the screen's background."""
    hits = scr.find(f' {name} ')
    if not hits:
        return False
    x, y = hits[0]
    return scr.cell(x + 1, y).bg != scr.cell(0, y).bg


# The last entry of each menu that menu_config() makes, never booted. Only
# End selects it, so the menu showing it selected tells that every key sent
# before has been taken in.
SENTINEL = 'Sentinel'
# Digit keys boot the menu's first 9 entries.
MENU_DIGITS = 9


def skip_without_trace_log(t):
    if not qemu_takes(t.port.qemu, '-trace', 'file=/dev/null'):
        t.skip('QEMU was built without its log trace backend')


def menu_config(entries):
    """A menu of entries, config text, of at most MENU_DIGITS, for
    menu_boot() to boot from."""
    return 'timeout: no\n' + ''.join(entries) + entry(SENTINEL)


def screen_look(t, m):
    """What m's screen shows, ('panic', its message), ('menu', whether the
    sentinel is selected), or None, and the decoded screen."""
    msg, scr = shown_panic(t, m)
    if msg is not None:
        return ('panic', msg), scr
    if scr is not None and scr.find('ARROWS'):
        return ('menu', entry_selected(scr, SENTINEL)), scr
    return None, scr


def menu_look(t, m):
    """screen_look(), its look None unless the next one agrees."""
    look, _ = screen_look(t, m)
    # One taken while the screen is redrawn can hold rows half drawn.
    time.sleep(SETTLE_INTERVAL)
    again, scr = screen_look(t, m)
    return (look if again == look else None), scr


def press_until(t, m, key, done, timeout=60):
    """Press key until m's screen settles on a look that done() takes, and
    return that look and the screen. The key goes again only once the screen has left the
    menu and come back to it with the sentinel unselected, so that each
    press is taken in before the next: QEMU's PS/2 and USB keyboards drop
    what overflows their queues, which a burst does while the host stalls
    the guest, and edk2's USB keyboard driver repeats a key whose release it
    sees late, as such a guest can."""
    deadline = time.monotonic() + timeout * t.port.timeout_scale
    look, _ = menu_look(t, m)
    left = look is None or look[0] != 'menu'
    m.press(key)
    while True:
        look, scr = menu_look(t, m)
        if look is not None and done(look):
            m.keys_taken()
            return look, scr
        if look is None or look[0] != 'menu':
            left = True
        elif left and not look[1]:
            m.keys_taken()
            m.press(key)
            left = False
        if m.exited() or time.monotonic() > deadline:
            t.fail(f'pressing {key} left the screen at {look!r}')
        time.sleep(0.2)


def menu_sync(t, m, timeout=60):
    """Take a menu that menu_config() made, or one of its panics, to the menu
    with the sentinel selected."""
    press_until(t, m, 'end', lambda look: look == ('menu', True), timeout)


def menu_boot(t, m, index, timeout=60):
    """Boot the entry index of a menu that menu_config() made with its digit
    key, which selects and boots it at once, and return the panic message and
    the screen. A repeat of the key can only boot the same entry again, or
    take the menu back from its panic."""
    menu_sync(t, m, timeout)
    look, scr = press_until(t, m, str(index + 1), lambda look: look[0] == 'panic', timeout)
    return look[1], scr


def panics_in_turn(t, entries, boot, timeout=60):
    """Boot each of entries, menu entries as config text, in turn, from the
    menus of machines that boot(config) starts; return the panic messages."""
    msgs = []
    for first in range(0, len(entries), MENU_DIGITS):
        group = entries[first:first + MENU_DIGITS]
        m = boot(menu_config(group))
        t.wait_text(m, 'ARROWS', timeout)
        msgs += [menu_boot(t, m, i, timeout)[0] for i in range(len(group))]
        m.stop()
    return msgs


COUNTDOWN = re.compile(r'Booting automatically in ([0-9.]+)\.\.\.')


def countdown_start(t, m, timeout=60):
    """The value the menu's countdown starts from, which a screenshot may show
    ticked down already: the serial line keeps every update, however long a
    check takes to look. The menu needs serial: yes, which on UEFI also has
    the firmware's console draw over the screen."""
    deadline = time.monotonic() + timeout * t.port.timeout_scale
    while True:
        found = COUNTDOWN.search(vt_mod.plain(m.stream('serial').raw()))
        if found:
            return found.group(1)
        if m.exited() or time.monotonic() > deadline:
            t.fail('no countdown on the serial line')
        time.sleep(0.2)


def countdown_stopped(t, m, seconds=3):
    """Whether the countdown, gone from the screen, stays gone for seconds,
    where a running one is redrawn every second."""
    deadline = time.monotonic() + seconds * t.port.timeout_scale
    while time.monotonic() < deadline:
        if 'Booting automatically' in screen_text(t.screen(m, 'poll')):
            return False
        time.sleep(0.5)
    return True


def wait_done_or_panic(t, m, channel, timeout=60):
    """Wait for a payload's "E DONE" on channel or a panic on screen; return
    ('done', None) or ('panic', message)."""
    deadline = time.monotonic() + timeout * t.port.timeout_scale
    while True:
        if 'E DONE' in m.stream(channel).text():
            return 'done', None
        try:
            scr = t.screen(m, 'poll')
        except Exception:
            scr = None
        msg = panic_message(scr) if scr is not None else None
        if msg is not None:
            return 'panic', msg
        text = screen_text(scr) if scr is not None else ''
        if m.exited() or time.monotonic() > deadline:
            t.fail(f'neither E DONE on {channel} nor a panic; screen:\n{text}')
        time.sleep(0.5)


def boot_entry(t, config, tree=None, files=None, kernel_variant='full', disk_kwargs=None, **machine):
    """Boot a disk holding a config, and the check executable as
    /boot/kernel.elf."""
    from harness.media import Tree
    tree = tree or Tree()
    if kernel_variant is not None:
        tree.add('/boot/kernel.elf', HostFile(kernel_file(t, kernel_variant)))
    for path, data in (files or {}).items():
        tree.add(path, data)
    t.limine_files(config, tree)
    disk = t.boot_disk(tree, **(disk_kwargs or {}))
    return t.boot(disk, **machine), disk
