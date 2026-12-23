import os
import subprocess
import time

from harness.api import check
from harness.env import SRCDIR
from harness.media import HostFile, Tree
from harness.ports import ALL_PORTS, UEFI_PORTS, Drive
from harness.report import Report
from harness.screen import Font, flanterm_geometry
from cases._common import kernel_file, shown_panic
from cases.bios_quirks import record_disk
from cases.menu import booted_cmdline, menu_entry, tree_menu
from cases.mouse import ABS_MAX, Pointer, selected
from cases.tsc import SIM, build_cc

# The menu's pointer beyond what mouse.py covers: the pointer in VGA text
# mode, and on a rotated interface, and keys typed while a PS/2 mouse is set
# up.


def boot_with_mouse(t, config, mouse):
    tree = Tree()
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, 'full')))
    t.limine_files(config, tree)
    return t.boot(drives=[Drive(t.boot_disk(tree).path)], mouse=mouse)


@check(ports=['bios'], tags=['mouse'])
def mouse_textmode(t):
    """In VGA text mode the pointer is the text cursor, and clicks work the
    same [intent]."""
    m = boot_with_mouse(t, 'graphics: no\n' + tree_menu(), 'ps2')
    scr = t.wait_text(m, 'ARROWS')
    p = Pointer(t, m, scr)
    p.park(p.point_at(scr, 'Last'))
    t.wait_screen(m, lambda s: selected(s, 'Last'), desc='Last selected')
    p.point_at(scr, 'Last')
    m.mouse_click()
    t.expect_eq(booted_cmdline(t, m), 'last', 'a click booted Last')


@check(ports=ALL_PORTS, tags=['mouse'])
def mouse_rotated(t):
    """On a rotated interface the pointer is drawn turned with it; moving it,
    the wheel and the right button change nothing a key cannot set back."""
    for degrees in (90, 180, 270):
        mouse = 'ps2' if not t.port.is_uefi else 'virtio-tablet-pci'
        m = boot_with_mouse(t, f'interface_rotation: {degrees}\n' + tree_menu(), mouse)
        t.wait_text(m, 'ARROWS', rotate=360 - degrees)
        if t.port.is_uefi:
            for x, y in ((0x1000, 0x1000), (0x4000, 0x6000), (0x7000, 0x2000)):
                m.mouse_abs(x, y)
                time.sleep(0.15)
        else:
            for dx, dy in ((100, 50), (-30, 120), (60, -60)):
                m.mouse_move(dx, dy)
                time.sleep(0.05)
        m.mouse_wheel(1)
        m.mouse_click('right')
        time.sleep(0.3)
        m.press('home', 'ret')
        t.expect_eq(booted_cmdline(t, m), 'first', f'{degrees}: Home and Enter still boot the first entry')
        m.stop()


@check(ports=UEFI_PORTS, tags=['mouse'])
def mouse_rotated_absolute(t):
    """On a rotated interface an absolute pointer's position is one on the
    screen as the firmware drives it, as a tablet's is, and not on the
    interface drawn turned: a click where an entry shows boots it [intent]."""
    font = Font()
    for degrees in (90, 180, 270):
        m = boot_with_mouse(t, f'interface_rotation: {degrees}\n' + tree_menu(), 'virtio-tablet-pci')
        scr = t.wait_text(m, 'ARROWS', rotate=360 - degrees)
        img = m.screendump()
        hits = scr.find(' Last ')
        t.require(hits, f'{degrees}: Last on screen')
        col, row = hits[0][0] + 1 + len('Last') // 2, hits[0][1]
        # The middle of that cell on the interface, then where Flanterm puts
        # it on the screen.
        width, height = (img.width, img.height) if degrees == 180 else (img.height, img.width)
        _, _, off_x, off_y = flanterm_geometry(width, height, font)
        x, y = off_x + col * font.cell_w + font.cell_w // 2, off_y + row * font.cell_h + font.cell_h // 2
        px, py = {90: (height - 1 - y, x), 180: (width - 1 - x, height - 1 - y), 270: (y, width - 1 - x)}[degrees]
        m.mouse_abs(int((px + 0.5) * ABS_MAX / img.width), int((py + 0.5) * ABS_MAX / img.height))
        time.sleep(0.15)
        m.mouse_click()
        t.expect_eq(booted_cmdline(t, m), 'last', f'{degrees}: a click where Last shows booted it')
        m.stop()


@check(ports=['bios'], tags=['mouse'])
def mouse_setup_keeps_keys(t):
    """Keys typed while the menu comes up and sets the mouse up all count, and
    the mouse works [intent]."""
    names = [f'Entry {i}' for i in range(7)]
    config = 'timeout: 60\nquiet: yes\n' + ''.join(menu_entry(1, name, name.lower()) for name in names)
    m = boot_with_mouse(t, config, 'ps2')
    # The countdown runs unseen, and the first key has the menu come up.
    time.sleep(3 * t.port.timeout_scale)
    m.send_key('spc', hold_ms=1)
    for _ in names[1:]:
        time.sleep(0.01 * t.port.timeout_scale)
        m.send_key('j', hold_ms=1)
    scr = t.wait_screen(m, lambda s: selected(s, names[-1]), timeout=10, desc=f'{names[-1]} selected')
    p = Pointer(t, m, scr)
    p.point_at(scr, names[2])
    m.mouse_click()
    t.expect_eq(booted_cmdline(t, m), names[2].lower(), 'a click booted the entry')


@check(ports=['bios'], tags=['mouse'])
def mouse_setup_keeps_keyboard_state(t):
    """A keyboard interface that the firmware left disabled is so all the time,
    and one that it left enabled is enabled at the end [intent]."""
    tree = Tree()
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, 'full')))
    t.limine_files(tree_menu(), tree)
    disk = t.boot_disk(tree).path
    for disabled in (True, False):
        desc = 'disabled' if disabled else 'enabled'
        drives = ([record_disk(t, 'quirk-keyboardoff')] if disabled else []) + [Drive(disk)]
        m = t.boot(drives=drives, mouse='ps2')
        scr = t.wait_text(m, 'ARROWS')
        # Kept by the keyboard while disabled, it would select another entry.
        if disabled:
            m.send_key('down', may_drop=True)
            time.sleep(0.5 * t.port.timeout_scale)
            t.check(selected(t.screen(m), 'First'), f'{desc}: no key reaches the menu')
        p = Pointer(t, m, scr)
        p.point_at(scr, 'Last')
        m.mouse_click()
        t.expect_eq(booted_cmdline(t, m), 'last', f'{desc}: a click booted Last')
        m.hmp('o /b 0x64 0x20')
        command_byte = int(m.hmp('i /b 0x60').split('=')[1], 16)
        t.expect_eq((command_byte & 0x10) != 0, disabled, f'{desc}: so in the command byte {command_byte:#x}')
        m.stop()


@check(ports=['bios'], tags=['mouse'])
def mouse_setup_keys_simulated(t):
    """On the keyboard controller checks/sim/i8042.c simulates, keys typed at
    any time while the mouse is set up, found or not, or shut down, reach the
    BIOS, the keyboard stays enabled or disabled as the firmware left it, and
    the command byte ends as it was [intent]."""
    with open(os.path.join(SRCDIR, 'common', 'drivers', 'mouse.c')) as f:
        code = f.read()
    flush = code.index('void mouse_flush(void) {')
    with open(t.path('mouse_i8042.h'), 'w') as f:
        f.write(code[code.index('#define I8042_DATA'):code.index('static int process_packet_byte')]
                + code[flush:code.index('\n}', flush) + 2] + '\n')
    exe = t.path('i8042')
    res = subprocess.run(build_cc(t) + ['-std=gnu11', '-O2', '-I', t.workdir, os.path.join(SIM, 'i8042.c'),
                                        '-o', exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    t.require(res.returncode == 0, 'building the simulation failed:\n' + res.stdout.decode(errors='replace'))
    r = Report(subprocess.run([exe], stdout=subprocess.PIPE, timeout=120).stdout.decode(), 'B I8042-SIM')
    t.require(r.done is not None, 'the simulation did not finish')
    for name in ('mouse', 'early_key', 'late_key', 'moving', 'aux_off', 'bios_gates', 'no_mouse', 'off',
                 'off_early_key', 'off_late_key', 'off_bios_gates', 'off_no_irq', 'off_no_mouse', 'ignores_gating',
                 'off_ignores_gating'):
        runs, failures = r[name].split()
        t.expect_eq(failures, '0', f'{name}: of {runs} runs, those failing, first {r.get(name + ".first")}')


@check(ports=['bios'], tags=['mouse', 'hostile'])
def mouse_moved_after_halting_panic(t):
    """After a panic in the menu that halts, here over an NMI, moving the
    mouse does not keep Ctrl+Alt+Del from rebooting [intent]."""
    deadline = time.monotonic() + 60 * t.port.timeout_scale
    m = msg = None
    while msg is None:
        t.require(time.monotonic() < deadline, 'no NMI reached Limine')
        if m is None:
            m = boot_with_mouse(t, tree_menu(), 'ps2')
            t.wait_text(m, 'ARROWS')
        # The BIOS takes those that come while the menu waits for input, so
        # the pointer moves, for Limine to have work of its own.
        try:
            for step in (30, -30) * 10:
                m.mouse_move(step, step)
                m.qmp.cmd('inject-nmi')
        except ConnectionError:
            # One that comes while the processor changes modes for a BIOS call
            # finds no handler, and resets the machine.
            m = None
            continue
        msg, _ = shown_panic(t, m)
    t.check(msg.startswith('NMI exception'), f'the panic: {msg!r}')
    for step in (30, -30) * 5:
        m.mouse_move(step, step)
        time.sleep(0.05)
    m.send_key('ctrl', 'alt', 'delete')
    m.wait_exit(10)
