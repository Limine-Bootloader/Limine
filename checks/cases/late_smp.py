import re
import time

from harness.api import check
from harness.gdb import HeldProcessors
from cases._common import boot_entry, check_report_clean, entry

# Processors that take longer to start than Limine waits for them, as those of
# a virtual machine on a busy host can. QEMU's GDB stub holds them until then.


def program_counters(t, m):
    """The address each processor is at, a physical one in real mode."""
    out = []
    for cpu in re.split(r'CPU#\d+', m.hmp('info registers -a'))[1:]:
        pc = int(re.search(r'\b(?:[RE]IP|PC)[ =]+([0-9a-f]+)', cpu, re.I)[1], 16)
        if t.port.is_x86:
            pc += int(re.search(r'CS =[0-9a-f]+ ([0-9a-f]+)', cpu)[1], 16)
        out.append(pc)
    return out


def boot_held(t, count, config=''):
    """Boot a machine with three processors to the menu, hold count of the two
    that wait to be started, and boot the entry. Returns the machine, the stub,
    and the numbers of the processors held."""
    m, _ = boot_entry(t, f'timeout: no\n{config}' + entry('Test', path='boot():/boot/kernel.elf'), smp=3)
    t.wait_text(m, 'ARROWS', 60)
    # The two that wait to be started do so at the same address.
    counters = program_counters(t, m)
    waiting = [n for n, pc in enumerate(counters) if counters.count(pc) == 2]
    t.require(len(waiting) == 2, f'two processors wait: {counters}')
    held = waiting[:count]
    stub = HeldProcessors(m, held)
    m.press('ret')
    return m, stub, held


def expect_kept(t, m, r, processor):
    """The processor comes to be in memory that the kernel is told to leave
    alone, and stays there."""
    regions = [e.split() for e in r.indexed('memmap')]
    kept = [range(int(base, 16), int(base, 16) + int(size, 16)) for base, size, kind in regions
            if kind == 'reserved_mapped']
    deadline = time.monotonic() + 20 * t.port.timeout_scale
    seen = 0
    while seen < 3:
        time.sleep(0.5)
        t.require(not m.exited(), 'the machine runs on')
        pc = program_counters(t, m)[processor]
        seen = seen + 1 if any(pc in memory for memory in kept) else 0
        t.require(time.monotonic() < deadline, f'processor {processor} at {pc:#x}, outside of {kept}')


@check(ports=['bios', 'uefi-aarch64', 'uefi-riscv64', 'uefi-loongarch64'], tags=['limine-protocol', 'smp'])
def late_processor(t):
    """A processor that starts once the kernel runs is not listed, and is in no
    memory that the kernel may use [intent]. The next one starts as usual."""
    m, stub, (late,) = boot_held(t, 1)
    r = t.kernel_report(m)
    check_report_clean(t, r)
    t.expect_eq((r.int('mp.cpu_count'), r.int('mp.aps_started')), (2, 1), 'the processors listed, and started')
    stub.release()
    expect_kept(t, m, r, late)


@check(ports=['bios'], tags=['limine-protocol', 'smp'])
def late_processor_meanwhile(t):
    """A processor that starts while Limine waits for the next one does not get
    in the way of that one."""
    m, stub, (late, following) = boot_held(t, 2, 'serial: yes\nverbose: yes\n')
    m.wait_for('serial', re.compile(rb'candidate AP[^\n]*ID: %d' % following), 40)
    stub.release()
    r = t.kernel_report(m)
    check_report_clean(t, r)
    t.expect_eq((r.int('mp.cpu_count'), r.int('mp.aps_started')), (2, 1), 'the processors listed, and started')
    expect_kept(t, m, r, late)
