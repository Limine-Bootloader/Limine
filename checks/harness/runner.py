import argparse
import fnmatch
import importlib
import json
import multiprocessing
import os
import re
import shutil
import signal
import subprocess
import sys
import time
import traceback
from concurrent.futures import ProcessPoolExecutor, as_completed

from harness import api
from harness.env import Env, CHECKSDIR
from harness.ports import PORTS


def load_cases():
    casedir = os.path.join(CHECKSDIR, 'cases')
    for fn in sorted(os.listdir(casedir)):
        if fn.endswith('.py') and not fn.startswith('_'):
            importlib.import_module(f'cases.{fn[:-3]}')
    return api.REGISTRY


STATUS_WORDS = {'PASS': 'passed', 'FAIL': 'failed', 'ERROR': 'errored', 'SKIP': 'skipped'}
STATUS_COLOURS = {'PASS': '32', 'FAIL': '31', 'ERROR': '1;31', 'SKIP': '33'}


def painter(stream):
    """A function colouring text with an SGR code where stream is a terminal,
    unless NO_COLOR is set (no-color.org)."""
    if stream.isatty() and not os.environ.get('NO_COLOR') and os.environ.get('TERM') != 'dumb':
        return lambda text, code: f'\x1b[{code}m{text}\x1b[0m'
    return lambda text, code: text


def make(env, *args, **kwargs):
    """Run the build tree's make, which knows the toolchain that builds Limine,
    the ports it builds, and the firmware's release."""
    # It is GNU make, which some systems call gmake.
    program = os.environ.get('MAKE') or shutil.which('gmake') or 'make'
    # Before GNU make 4.4, a jobserver is a pair of file descriptors, which are
    # not open here, so a make that is told of them warns.
    flags = re.sub(r' ?--jobserver-\S+', '', os.environ.get('MAKEFLAGS', ''))
    return subprocess.run([program, '-C', env.builddir, *args], env=dict(os.environ, MAKEFLAGS=flags), **kwargs)


def fetch_firmware(env):
    if make(env, '-s', 'edk2-ovmf-bins').returncode != 0:
        raise SystemExit('fetching the UEFI firmware failed')


def build_payloads(env, jobs):
    res = make(env, f'-j{jobs or ""}', 'check-payloads', stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if res.returncode != 0:
        sys.stdout.write(res.stdout.decode(errors='replace'))
        raise SystemExit('building the check payloads failed')


class Result:
    def __init__(self, check, port, status, detail='', duration=0.0, workdir=None):
        self.check = check
        self.port = port
        self.status = status
        self.detail = detail
        self.duration = duration
        self.workdir = workdir

    @property
    def id(self):
        return f'{self.check.full_name}[{self.port}]'


class OutOfTime(BaseException):
    """Raised in a check past its budget, wherever it is. Not an Exception, as
    checks and the harness handle those."""


def run_one(env, check, port, coverage, keep):
    workdir = os.path.join(env.outdir, check.full_name, port)
    if os.path.exists(workdir):
        shutil.rmtree(workdir)
    ctx = api.Context(env, PORTS[port], workdir, coverage=coverage, budget=check.timeout)
    start = time.monotonic()
    status, detail = 'PASS', ''

    def watchdog(signum, frame):
        if time.monotonic() > ctx.deadline:
            raise OutOfTime(f'check exceeded its {check.timeout}s budget for one machine')

    # A signal gets the check out of whatever it waits for, such as a program,
    # which subprocess.run() then kills.
    signal.signal(signal.SIGALRM, watchdog)
    try:
        signal.setitimer(signal.ITIMER_REAL, 1, 1)
        try:
            check.func(ctx)
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0)
        if ctx.soft_failures:
            status = 'FAIL'
            detail = '\n'.join(ctx.soft_failures)
    except api.Skip as e:
        if ctx.soft_failures:
            status, detail = 'FAIL', '\n'.join(ctx.soft_failures)
        else:
            status, detail = 'SKIP', str(e)
    except (api.CheckFailure, AssertionError, api.CheckTimeout) as e:
        status = 'FAIL'
        detail = '\n'.join(ctx.soft_failures + [f'{e.__class__.__name__}: {e}'])
    except (Exception, OutOfTime):
        status = 'ERROR'
        detail = '\n'.join(ctx.soft_failures + [traceback.format_exc()])
    finally:
        if status in ('FAIL', 'ERROR'):
            for i, m in enumerate(ctx.machines):
                try:
                    if not m.exited():
                        m.screendump(f'failure-{i}').save_png(os.path.join(m.workdir, f'failure-{i}.png'))
                except Exception:
                    pass
        ctx.stop_all()
    if coverage is not None:
        coverage.collect(workdir)
    duration = time.monotonic() - start
    with open(os.path.join(workdir, 'result.txt'), 'w') as f:
        f.write(f'{status} {check.full_name}[{port}] {duration:.1f}s\n')
        if ctx.notes:
            f.write('\n'.join(ctx.notes) + '\n')
        if detail:
            f.write(detail + '\n')
    if status in ('PASS', 'SKIP') and not keep:
        # Images dominate the size of a run; logs and screenshots stay.
        for root, _, files in os.walk(workdir):
            for fn in files:
                if fn.endswith(('.img', '.iso', '.fd', '.ppm')) and not fn.startswith('keep-'):
                    os.unlink(os.path.join(root, fn))
    return Result(check, port, status, detail, duration, workdir)


def select(checks, patterns, tags):
    """The checks named by one of patterns, if any, and tagged with one of tags,
    if any. What no check matches on any port is a typing mistake, and a
    ValueError."""
    def named(check, pattern):
        return fnmatch.fnmatch(check.full_name, pattern) or pattern in check.full_name

    for pattern in patterns:
        if not any(named(c, pattern) for c in checks):
            raise ValueError(f'no check matches {pattern!r}')
    for tag in tags:
        if not any(tag in c.tags for c in checks):
            raise ValueError(f'no check has the tag {tag!r}')
    selected = [c for c in checks if (not patterns or any(named(c, p) for p in patterns))
                and (not tags or set(tags) & set(c.tags))]
    if not selected:
        raise ValueError('no check has both a name and a tag asked for')
    return selected


def main(argv=None):
    ap = argparse.ArgumentParser(description='Run the Limine checks under QEMU.')
    ap.add_argument('-k', '--filter', action='append', default=[],
                    help='only checks whose name matches this glob (repeatable)')
    ap.add_argument('-p', '--port', action='append', default=[], choices=PORTS, metavar='PORT',
                    help=f'only these ports ({", ".join(PORTS)})')
    ap.add_argument('-t', '--tag', action='append', default=[], help='only checks with this tag')
    ap.add_argument('-j', '--jobs', type=int, nargs='?', default=1,
                    help='how many checks to run at a time, all if no number is given (default: 1)')
    ap.add_argument('--builddir', help='Limine build directory (default: the source tree)')
    ap.add_argument('--outdir', help='where results go (default: <builddir>/checks-results)')
    ap.add_argument('--ovmfdir', help='directory with the UEFI firmware images')
    ap.add_argument('--no-build', action='store_true', help='do not (re)build the check payloads')
    ap.add_argument('--keep', action='store_true', help='keep disk images of passing checks')
    ap.add_argument('--list', action='store_true', help='list the selected checks and exit')
    ap.add_argument('--coverage', action='store_true',
                    help='record executed Limine code and report line coverage')
    args = ap.parse_args(argv)
    if args.jobs is not None and args.jobs < 1:
        ap.error('-j takes a positive number')

    env = Env(args.builddir, args.outdir, args.ovmfdir)
    try:
        checks = select(load_cases(), args.filter, args.tag)
    except ValueError as e:
        ap.error(str(e))
    selected = []
    # Unless asked for by name, ports the build left out are left out here.
    unbuilt = set()
    for name, port in PORTS.items():
        if not args.port and not os.path.exists(env.bin(port.efi_name if port.is_uefi else 'limine-bios.sys')):
            unbuilt.add(name)
    for c in checks:
        for p in c.ports:
            if (args.port and p not in args.port) or p in unbuilt:
                continue
            selected.append((c, p))
    if unbuilt:
        print(f'not built, left out: {", ".join(sorted(unbuilt))}', flush=True)

    if args.list:
        for c, p in selected:
            print(f'{c.full_name}[{p}]')
        return 0

    if args.ovmfdir is None and any(PORTS[p].is_uefi for _, p in selected):
        fetch_firmware(env)
    if not args.no_build:
        print('Building the programs the checks boot', flush=True)
        build_payloads(env, args.jobs)

    coverage = None
    if args.coverage:
        from harness.coverage import Coverage
        coverage = Coverage(env)

    os.makedirs(env.outdir, exist_ok=True)
    results = []
    start = time.monotonic()
    # A process for each check, so that checks' Python work, such as decoding
    # screens, runs side by side rather than in turns at the interpreter lock.
    os.environ['PYTHONPATH'] = os.pathsep.join(filter(None, (CHECKSDIR, os.environ.get('PYTHONPATH'))))
    # Logging every translated block slows emulation.
    if coverage is not None:
        os.environ.setdefault('LIMINE_CHECK_SLOWDOWN', '3')
        os.environ['LLVM_PROFILE_FILE'] = coverage.host_profile_pattern
    if not selected:
        print('No check runs selected')
        return 0
    paint = painter(sys.stdout)
    total = len(selected)
    width = len(str(total))
    # Details line up with the check's name, after its count, status and time.
    indent = ' ' * len(f'[{total}/{total}] {"PASS":5} {0:6.1f}s  ')
    used = {p for _, p in selected}
    jobs = args.jobs or total
    print(f'Running {total} check runs on {", ".join(p for p in PORTS if p in used)}, '
          f'{jobs} at a time\n', flush=True)
    with ProcessPoolExecutor(max_workers=jobs, mp_context=multiprocessing.get_context('forkserver')) as pool:
        futures = [pool.submit(run_one, env, c, p, coverage, args.keep) for c, p in selected]
        for done, future in enumerate(as_completed(futures), 1):
            r = future.result()
            results.append(r)
            line = f'[{done:{width}}/{total}] {paint(f"{r.status:5}", STATUS_COLOURS[r.status])} {r.duration:6.1f}s  {r.id}'
            if r.status == 'SKIP' and r.detail:
                line += f' ({r.detail.splitlines()[0]})'
            print(line, flush=True)
            if r.status in ('FAIL', 'ERROR'):
                for detail in r.detail.rstrip().split('\n')[:40]:
                    print(f'{indent}{detail}')
                print(f'{indent}artifacts: {r.workdir}')

    counts = {}
    for r in results:
        counts[r.status] = counts.get(r.status, 0) + 1
    summary = ', '.join(paint(f'{counts[s]} {STATUS_WORDS[s]}', STATUS_COLOURS[s])
                        for s in STATUS_WORDS if s in counts)
    minutes, seconds = divmod(round(time.monotonic() - start), 60)
    elapsed = f'{minutes}m {seconds:02}s' if minutes else f'{seconds}s'
    print(f'\n{len(results)} check runs in {elapsed}: {summary}')
    failed = sorted(r.id for r in results if r.status in ('FAIL', 'ERROR'))
    if failed:
        print('\nFailed:\n' + '\n'.join(f'  {f}' for f in failed))
    with open(os.path.join(env.outdir, 'results.json'), 'w') as f:
        json.dump([{'check': r.check.full_name, 'port': r.port, 'status': r.status,
                    'duration': round(r.duration, 2), 'detail': r.detail} for r in results],
                  f, indent=1)
    if coverage is not None:
        coverage.report(os.path.join(env.outdir, 'coverage'), [r.workdir for r in results])
    return 1 if counts.get('FAIL') or counts.get('ERROR') else 0
