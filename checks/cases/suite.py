import os
import signal
import time

from harness.api import check
from harness.ports import ALL_PORTS
from cases._common import boot_entry, entry, panics_in_turn
from cases.menu import boot_menu, tree_menu, wait_menu

# The suite's own workings.


@check(ports=['bios'], tags=['suite'], timeout=120)
def budget_per_machine(t):
    """A check's budget restarts with each machine it starts, so that one
    starting many on a slow host is not stopped as hung [intent]."""
    t.deadline = time.monotonic() + 30
    t.machine(start=False)
    left = t.deadline - time.monotonic()
    t.check(left > 90 * t.port.timeout_scale, f'budget left once a machine started: {left:.0f}s')


def stalled(m):
    """m, made to stall just after every other key it is sent, which edk2's
    USB keyboard driver takes for the key being held, and repeats."""
    send_key = m.send_key
    sent = [0]

    def stalling(*keys, **kwargs):
        send_key(*keys, **kwargs)
        sent[0] += 1
        if sent[0] % 2 == 1:
            time.sleep(0.02)
            os.kill(m.proc.pid, signal.SIGSTOP)
            time.sleep(1.5)
            os.kill(m.proc.pid, signal.SIGCONT)

    m.send_key = stalling
    return m


@check(ports=ALL_PORTS, tags=['suite', 'menu'])
def panics_in_turn_stalled(t):
    """panics_in_turn() boots each entry it means, and reads the panic of
    that entry, however late the guest takes its keys in [intent]."""
    paths = [f'boot():/missing{i}' for i in range(3)]
    msgs = panics_in_turn(t, [entry(f'E{i}', path=path) for i, path in enumerate(paths)],
                          lambda config: stalled(boot_entry(t, config, kernel_variant=None)[0]))
    t.expect_eq(msgs, [f'limine: Failed to open executable with path `{path}`. Is the path correct?'
                       for path in paths], 'the panics')


@check(ports=['bios'], tags=['suite'])
def key_queue_guarded(t):
    """Keys past what QEMU's keyboards queue for a stalled guest are refused,
    but for keys that may be lost, until those sent are seen taking effect
    [intent]."""
    m = boot_menu(t, tree_menu())
    wait_menu(t, m)
    m.press('down', 'down', 'down')
    try:
        m.press('down')
        refused = False
    except ValueError:
        refused = True
    t.check(refused, 'a fourth Down refused')
    m.press('down', may_drop=True)
    t.wait_text(m, 'ARROWS')
    m.press('down')
