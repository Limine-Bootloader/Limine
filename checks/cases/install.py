import os
import shutil
import subprocess

from harness.api import check
from harness.env import SRCDIR

# make install and make uninstall, run in the build tree into a DESTDIR of the
# check's own.


def make(t, *args):
    """Run the build tree's make quietly, apart from any make running the
    checks, giving its exit status and output."""
    make_command = os.environ.get('MAKE') or shutil.which('gmake') or 'make'
    env = {k: v for k, v in os.environ.items() if k not in ('MAKEFLAGS', 'MFLAGS', 'MAKELEVEL')}
    res = subprocess.run([make_command, '-s', '--no-print-directory', '-C', t.env.builddir, *args],
                         env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return res.returncode, res.stdout.decode(errors='replace')


@check(ports=['bios'], tags=['build'])
def install_prefix_spaces(t):
    """The host tool reports the configured data directory including spaces."""
    prefix = t.path('with spaces')
    subprocess.run([os.path.join(SRCDIR, 'configure'), '--prefix=' + prefix],
                   cwd=t.workdir, check=True, stdout=subprocess.PIPE)
    tool = t.path('bin/limine')
    code, out = make(t, '-C', t.workdir, tool)
    t.require(code == 0, out)
    path = subprocess.check_output([tool, '--print-datadir']).decode().rstrip('\n')
    t.expect_eq(path, os.path.join(prefix, 'share', 'limine'), 'data directory')


def files_under(root):
    return sorted(os.path.relpath(os.path.join(d, f), root) for d, _, fs in os.walk(root) for f in fs)


@check(ports=['bios'], tags=['build'])
def install_uninstall(t):
    """make uninstall removes every file make install put in place, and the
    documentation and data directories, which install made, but keeps a data
    directory holding other files; it says nothing about the directories it
    leaves, or finds missing."""
    destdir = t.path('destdir')
    os.makedirs(destdir)
    code, out = make(t, 'uninstall', f'DESTDIR={destdir}')
    t.expect_eq((code, out), (0, ''), 'uninstall with nothing installed')

    code, out = make(t, 'install', f'DESTDIR={destdir}')
    t.require(code == 0, f'install succeeded: {out}')
    installed = files_under(destdir)
    docdir = next((os.path.dirname(f) for f in installed if os.path.basename(f) == 'COPYING'), None)
    t.require(docdir is not None, f'install put COPYING in place: {installed}')
    res = subprocess.run([t.env.bin('limine'), '--print-datadir'], stdout=subprocess.PIPE)
    datadir = os.path.relpath(destdir + res.stdout.decode().strip(), destdir)
    t.require(os.path.isdir(os.path.join(destdir, datadir)), f'install made {datadir}')

    code, out = make(t, 'uninstall', f'DESTDIR={destdir}')
    t.expect_eq((code, out), (0, ''), 'uninstall')
    t.expect_eq(files_under(destdir), [], 'files left behind')
    for d in (docdir, datadir):
        t.check(not os.path.exists(os.path.join(destdir, d)), f'{d} removed')

    code, out = make(t, 'install', f'DESTDIR={destdir}')
    t.require(code == 0, f'install succeeded again: {out}')
    other = os.path.join(datadir, 'other')
    with open(os.path.join(destdir, other), 'w') as f:
        f.write('not installed by Limine\n')
    code, out = make(t, 'uninstall', f'DESTDIR={destdir}')
    t.expect_eq((code, out), (0, ''), 'uninstall with another file in the data directory')
    t.expect_eq(files_under(destdir), [other], 'only the other file left')
