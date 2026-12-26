import copy
import os
import shutil
import signal
import subprocess
import sys
import time

from harness.api import CheckFailure, Skip, check
from harness.env import SRCDIR
from harness.qemu import CheckTimeout
from harness.ports import ALL_PORTS
from cases._common import boot_entry, entry, entry_selected, panics_in_turn, skip_without_trace_log
from cases.menu import boot_menu, tree_menu, wait_menu
from cases.pxe import pxe_boot

# The suite's own workings.


@check(ports=['bios'], tags=['suite'])
def no_bytecode_cached(t):
    """Run other than through make check, which tells Python not to, the suite
    still caches no bytecode beside its sources."""
    env = {k: v for k, v in os.environ.items()
           if k not in ('PYTHONDONTWRITEBYTECODE', 'PYTHONPYCACHEPREFIX')}
    checks = os.path.join(SRCDIR, 'checks')
    start = time.time_ns()
    res = subprocess.run([sys.executable, os.path.join(checks, 'run-checks'), '--builddir',
                          t.env.builddir, '--list'], env=env, stdout=subprocess.DEVNULL,
                         stderr=subprocess.PIPE)
    t.require(res.returncode == 0, f'run-checks --list fails: {res.stderr.decode()}')
    written = sorted(os.path.relpath(os.path.join(d, f), checks) for d, _, files in os.walk(checks)
                     for f in files if f.endswith('.pyc')
                     and os.stat(os.path.join(d, f)).st_mtime_ns >= start)
    t.expect_eq(written, [], 'bytecode written beside the checks')


@check(ports=['bios'], tags=['suite'])
def selection_mistakes(t):
    """A port, name, or tag that does not exist is an error, and so are a name
    and a tag that share no check. A port that lacks the check is not."""
    def listed(*args):
        res = subprocess.run([sys.executable, os.path.join(SRCDIR, 'checks', 'run-checks'), '--builddir',
                              t.env.builddir, '--list', *args], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
        return res.returncode, res.stdout.decode()

    for args, mistake in ((('-p', 'bois'), 'bois'),
                          (('-k', 'suite.*', '-k', 'siute.*'), "no check matches 'siute.*'"),
                          (('-t', 'suite', '-t', 'siute'), "no check has the tag 'siute'"),
                          (('-k', 'suite.*', '-t', 'dtb'), 'no check matches both')):
        code, out = listed(*args)
        t.expect_eq(code, 2, f'{args} refused: {out}')
        t.check(mistake in out, f'{args}: the mistake named: {out}')
    t.expect_eq(listed('-p', 'uefi-ia32', '-k', 'suite.selection_mistakes'), (0, ''), 'nothing listed on another port')
    t.expect_eq(listed('-p', 'bios', '-k', 'suite.selection_mistakes'), (0, 'suite.selection_mistakes[bios]\n'),
                'one check listed')


@check(ports=['bios'], tags=['suite'])
def firmware_fetched_where_needed(t):
    """The UEFI firmware is fetched only for checks on a UEFI port, and not if
    --ovmfdir gives it."""
    log, make = t.path('make.log'), t.path('make')
    with open(make, 'w') as f:
        f.write('#!/bin/sh\necho "$*" >>make.log\nexit 1\n')
    os.chmod(make, 0o755)
    for args, wanted in ((('-p', 'bios'), False), (('-p', 'bios', '-p', 'uefi-x86-64'), True),
                         (('-p', 'uefi-x86-64', '--ovmfdir', t.workdir), False)):
        open(log, 'w').close()
        # This make fails, so no check runs.
        res = subprocess.run([sys.executable, os.path.join(SRCDIR, 'checks', 'run-checks'), '--builddir',
                              t.env.builddir, '--outdir', t.path('results'), *args], cwd=t.workdir,
                             env=dict(os.environ, MAKE=make), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        t.require(res.returncode == 1, f'{args}: run-checks stopped: {res.stdout.decode()}')
        with open(log) as f:
            t.expect_eq('edk2-ovmf-bins' in f.read(), wanted, f'{args}: whether the firmware is fetched')


@check(ports=['bios'], tags=['suite'])
def jobs_as_make_has_them(t):
    """-j means what it means to make, for building the programs too."""
    log, make = t.path('make.log'), t.path('make')
    with open(make, 'w') as f:
        f.write('#!/bin/sh\necho "$*" >make.log\n')
    os.chmod(make, 0o755)

    def run(*args):
        res = subprocess.run([sys.executable, os.path.join(SRCDIR, 'checks', 'run-checks'), '--builddir',
                              t.env.builddir, '--outdir', t.path('results'), '-p', 'bios',
                              '-k', 'suite.missing_tools_skip', '-k', 'suite.selection_mistakes',
                              '-k', 'suite.budget_per_machine', *args], cwd=t.workdir,
                             env=dict(os.environ, MAKE=make), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return res.returncode, res.stdout.decode()

    for args, option, jobs in (((), '-j1', 1), (('-j2',), '-j2', 2), (('-j',), '-j', 3)):
        code, out = run(*args)
        t.expect_eq(code, 0, f'{args}: {out}')
        t.check(f'3 check runs on bios, {jobs} at a time' in out, f'{args}: {jobs} at a time: {out}')
        with open(log) as f:
            t.expect_eq(f.read().split()[-2:], [option, 'check-payloads'], f'{args}: how the programs are built')
    t.expect_eq(run('-j0')[0], 2, '-j0 refused')


@check(ports=['bios'], tags=['suite'])
def jobserver_left_out(t):
    """run-checks takes the jobserver out of the MAKEFLAGS it passes on."""
    log, make = t.path('make.log'), t.path('make')
    with open(make, 'w') as f:
        f.write('#!/bin/sh\necho "$MAKEFLAGS" >make.log\nexit 1\n')
    os.chmod(make, 0o755)
    for flags, kept in (('k --jobserver-fds=3,4 -j -- A=b', 'k -j -- A=b'),
                        ('k -j8 --jobserver-auth=3,4 -- A=b', 'k -j8 -- A=b')):
        subprocess.run([sys.executable, os.path.join(SRCDIR, 'checks', 'run-checks'), '--builddir',
                        t.env.builddir, '--outdir', t.path('results'), '-p', 'bios'], cwd=t.workdir,
                       env=dict(os.environ, MAKE=make, MAKEFLAGS=flags), stdout=subprocess.DEVNULL)
        with open(log) as f:
            t.expect_eq(f.read(), kept + '\n', f'what is left of {flags}')


@check(ports=['bios'], tags=['suite'], timeout=120)
def budget_per_machine(t):
    """A check's budget restarts with each machine it starts, so that one
    starting many on a slow host is not stopped as hung [intent]."""
    t.deadline = time.monotonic() + 30
    t.machine(start=False)
    left = t.deadline - time.monotonic()
    t.check(left > 90 * t.port.timeout_scale, f'budget left once a machine started: {left:.0f}s')


@check(ports=['bios'], tags=['suite'])
def exit_with_parent_optional(t):
    """Machines boot with a QEMU that does not take exit-with-parent."""
    with open(t.path('qemu'), 'w') as f:
        f.write('#!/bin/sh\n'
                'case "$*" in *exit-with-parent*) echo "not available on this platform" >&2; exit 1 ;; esac\n'
                f'exec {t.port.qemu} "$@"\n')
    os.chmod(t.path('qemu'), 0o755)
    t.port = copy.copy(t.port)
    t.port.qemu = t.path('qemu')
    wait_menu(t, boot_menu(t, tree_menu()))


@check(ports=['bios'], tags=['suite'])
def trace_log_optional(t):
    """Checks that need QEMU's trace log are skipped if QEMU has none."""
    with open(t.path('qemu'), 'w') as f:
        f.write('#!/bin/sh\n'
                'case "$*" in *-trace*) echo "not supported by the tracing backends" >&2; exit 1 ;; esac\n'
                f'exec {t.port.qemu} "$@"\n')
    os.chmod(t.path('qemu'), 0o755)
    skip_without_trace_log(t)
    t.port = copy.copy(t.port)
    t.port.qemu = t.path('qemu')
    try:
        skip_without_trace_log(t)
    except Skip:
        return
    t.fail('not skipped without a trace log')


@check(ports=['uefi-x86-64'], tags=['suite', 'cc'])
def cc_guests_refused(t):
    """A check whose guest QEMU cannot run is skipped, or fails where
    LIMINE_CHECK_CC_QEMU is set, and says what QEMU did, but for its
    warnings."""
    qemu = t.path('fake-x86_64')
    with open(qemu, 'w') as f:
        f.write('#!/bin/sh\necho "$0: warning: not that" >&2\necho "$0: no such guests" >&2\nexit 1\n')
    os.chmod(qemu, 0o755)
    given = os.environ.pop('LIMINE_CHECK_CC_QEMU', None)
    port = t.port
    try:
        for prefix, outcome in ((None, Skip), (t.path('fake-'), CheckFailure)):
            t.port = copy.copy(port)
            if prefix is None:
                t.port.qemu = qemu
            else:
                os.environ['LIMINE_CHECK_CC_QEMU'] = prefix
            try:
                t.machine(cc='sev')
                t.fail(f'{prefix}: the guest was started')
            except outcome as e:
                t.expect_eq(str(e), f'{qemu} cannot run sev guests: {qemu}: no such guests', f'{prefix}: why')
    finally:
        os.environ.pop('LIMINE_CHECK_CC_QEMU', None)
        if given is not None:
            os.environ['LIMINE_CHECK_CC_QEMU'] = given


@check(ports=['bios'], tags=['suite'])
def stopped_guest_noticed(t):
    """Waiting for a guest that QEMU has stopped ends at once, with what QEMU
    said."""
    m = boot_menu(t, tree_menu())
    wait_menu(t, m)
    m.may_stop = True
    command = m.qmp.cmd
    m.qmp.cmd = lambda name, **args: ({'status': 'internal-error'} if name == 'query-status'
                                      else command(name, **args))
    with open(os.path.join(m.workdir, 'qemu-stderr.log'), 'a') as f:
        f.write('the guest did wrong\n')
    for wait in (lambda: m.wait_for('serial', 'never written', 60), lambda: t.wait_text(m, 'never shown', 60)):
        start = time.monotonic()
        try:
            wait()
            t.fail('what never came was found')
        except CheckTimeout as e:
            t.check('QEMU stopped the guest (the guest did wrong)' in str(e), f'what the wait says: {e}')
        t.check(time.monotonic() - start < 10, 'the wait ended early')


RUN_ALONE = """
import os, signal, subprocess, sys
from harness import qemu, runner
from harness.api import CheckDef
from harness.env import Env, optional

def func(t):
    exec(sys.argv[1])

qemu.QMP_TIMEOUT = 5
result = runner.run_one(Env(sys.argv[2], sys.argv[3]), CheckDef(func, {}, ['bios'], [], 1, 'alone'), 'bios', None, False)
print(result.status, result.detail)
"""


def run_alone(t, body):
    """The status and detail of a check with a budget of 1s that runs body,
    Python code, in a process of its own."""
    return subprocess.run([sys.executable, '-c', RUN_ALONE, body, t.env.builddir, t.workdir],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60).stdout.decode()


@check(ports=['bios'], tags=['suite'])
def hung_checks_ended(t):
    """A check past its budget is ended even while it waits for a program or a
    QEMU that hangs [intent]."""
    for what, body in (('a program', "subprocess.run(['sleep', '300'])"),
                       ('QEMU', "m = t.machine(); os.kill(m.proc.pid, signal.SIGSTOP); m.qmp.cmd('query-status')")):
        out = run_alone(t, body)
        t.check(out.startswith('ERROR') and 'check exceeded its 1s budget' in out, f'{what}: {out}')


@check(ports=['bios'], tags=['suite'])
def missing_tools_skip(t):
    """A check is skipped for a missing tool, unless it has failed already."""
    t.expect_eq(run_alone(t, "optional('no-such-tool')"), 'SKIP no no-such-tool\n', 'a tool missing')
    t.expect_eq(run_alone(t, "t.check(False, 'it failed'); optional('no-such-tool')"), 'FAIL it failed\n',
                'a tool missing after a failure')


@check(ports=['bios', 'uefi-x86-64'], tags=['suite', 'pxe'])
def comma_in_paths(t):
    """Machines boot from disks, firmware, and network servers with a comma in
    their paths."""
    t.workdir = t.path('a,b')
    os.makedirs(t.workdir)
    machine = {}
    if t.port.is_uefi:
        machine['code_file'] = shutil.copy(t.env.ovmf(t.port.code), t.workdir)
    m = boot_menu(t, tree_menu(), **machine)
    wait_menu(t, m)
    m.stop()
    wait_menu(t, pxe_boot(t, {'/limine.conf': tree_menu()}, **machine))


def stalled(m):
    """m, made to stall just after every other key it is sent, as a loaded
    host can."""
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


@check(ports=ALL_PORTS, tags=['suite', 'menu'])
def keys_not_repeated(t):
    """A key a check sends is taken in once, however long the host stalls
    the guest just as it is [intent]: where the keyboard is a USB one, whose
    edk2 driver repeats a key it sees released late, keys go over the serial
    line."""
    m = boot_menu(t, tree_menu())
    wait_menu(t, m)
    for _ in range(3):
        m.press('home')
        t.wait_screen(m, lambda s: entry_selected(s, 'First'), desc='First selected')
        m.send_key('down')
        time.sleep(0.02)
        os.kill(m.proc.pid, signal.SIGSTOP)
        time.sleep(1.5)
        os.kill(m.proc.pid, signal.SIGCONT)
        t.wait_screen(m, lambda s: not entry_selected(s, 'First'), desc='the selection moved')
        # A repeat would come at the guest's next timer tick.
        time.sleep(t.port.timeout_scale)
        t.check(entry_selected(t.screen(m), 'Dir'), 'Down moved the selection once')
