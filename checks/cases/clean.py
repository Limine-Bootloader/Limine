import os
import shutil
import subprocess

from harness.api import check
from harness.env import SRCDIR

# The clean targets, run where configure was run on a copy of the source tree
# pared down to what configure and the makefiles read, which maintainer-clean
# is free to strip, with stand-ins for what the targets they undo leave.

# What configure reads, and the makefiles too as they are read. The test
# targets are in git checkouts alone.
SOURCE = ['configure', 'timestamps', 'GNUmakefile.in', 'config.h.in', 'man/man1/limine.1.in']
TEST_SOURCE = ['test.mk', 'test/test.mk']
# What ./bootstrap makes of them, which maintainer-clean removes.
BOOTSTRAPPED = ['configure', 'timestamps', 'build-aux']
# Where check-clean looks, and what the makefile lists at its start.
SOURCE_DIRS = ['checks/cases', 'checks/harness', 'stage1']

CONFIGURED = ['GNUmakefile', 'config.h', 'config.log', 'config.status', 'man/man1/limine.1']

# Stand-ins, in the build directory and in the source tree: what building and
# checking leave, what the test targets leave, what is fetched and what
# editors make, and the archives of make dist.
BUILT = ['bin/limine', 'host-build/CC', 'tools-build/limlzpack', 'decompressor-build/x.bin',
         'stage1.stamp', 'checks-build/x.efi', 'checks-results/results.json',
         'common-bios/limine.elf', 'common-uefi-ia32/x.o', 'common-uefi-x86-64/x.o',
         'common-uefi-aarch64/x.o', 'common-uefi-riscv64/x.o', 'common-uefi-loongarch64/x.o']
SOURCE_BUILT = ['checks/cases/__pycache__/x.cpython-314.pyc', 'checks/harness/__pycache__/y.pyc']
TESTED = ['test.hdd', 'mbrtest.hdd', 'test.iso', 'loopback_dev', 'test_image/boot/limine.conf']
SOURCE_TESTED = ['test/test.elf', 'test/limine.o']
FETCHED = ['edk2-ovmf-bins/ovmf-code-x86_64.fd', '.cache/clangd/x', 'compile_commands.json']
# A download cut short, which test-clean removes too.
PARTIAL = ['edk2-ovmf-bins.tar.gz']
ARCHIVES = ['limine-1.0.tar.gz', 'limine-1.0.tar.xz']


def listing(root):
    """Every file and directory under root, directories ending in a slash."""
    out = set()
    for d, dirs, files in os.walk(root):
        rel = os.path.relpath(d, root)
        out.update(os.path.normpath(os.path.join(rel, n)) + '/' for n in dirs)
        out.update(os.path.normpath(os.path.join(rel, n)) for n in files)
    return out


def plant(root, paths):
    for path in paths:
        full = os.path.join(root, path)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, 'w') as f:
            f.write('stand-in\n')


def setup(t, name, in_tree):
    """(source, build directory, the source's listing before configure, and
    whether it has the test targets), configured and planted."""
    src = t.path(name)
    tests = all(os.path.exists(os.path.join(SRCDIR, p)) for p in TEST_SOURCE)
    for path in SOURCE + (TEST_SOURCE if tests else []):
        os.makedirs(os.path.dirname(os.path.join(src, path)), exist_ok=True)
        shutil.copy(os.path.join(SRCDIR, path), os.path.join(src, path))
    shutil.copytree(os.path.join(SRCDIR, 'build-aux'), os.path.join(src, 'build-aux'))
    for d in SOURCE_DIRS:
        os.makedirs(os.path.join(src, d))
    pristine = listing(src)

    build = src if in_tree else t.path(name + '-build')
    os.makedirs(build, exist_ok=True)
    env = {k: v for k, v in os.environ.items()
           if not k.endswith('_FOR_TARGET') and k not in ('MAKEFLAGS', 'MFLAGS', 'MAKELEVEL')}
    res = subprocess.run([os.path.join(src, 'configure')], cwd=build, env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    t.require(res.returncode == 0, f'configure succeeded: {res.stdout.decode(errors="replace")}')

    plant(build, BUILT + FETCHED + PARTIAL + ARCHIVES + (TESTED if tests else []))
    plant(src, SOURCE_BUILT + (SOURCE_TESTED if tests else []))
    return src, build, pristine, tests


def make(t, build, target):
    make_command = os.environ.get('MAKE') or shutil.which('gmake') or 'make'
    env = {k: v for k, v in os.environ.items() if k not in ('MAKEFLAGS', 'MFLAGS', 'MAKELEVEL')}
    res = subprocess.run([make_command, '-s', '--no-print-directory', '-C', build, target], env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    t.require(res.returncode == 0, f'make {target} succeeded: {res.stdout.decode(errors="replace")}')


def clean_targets(t, in_tree):
    src, build, pristine, tests = setup(t, 'clean', in_tree)
    make(t, build, 'clean')
    gone = BUILT + SOURCE_BUILT + (TESTED + SOURCE_TESTED if tests else [])
    for path in gone:
        root = src if path in SOURCE_BUILT + SOURCE_TESTED else build
        t.check(not os.path.exists(os.path.join(root, path)), f'clean removed {path}')
    for path in CONFIGURED + FETCHED + ARCHIVES:
        t.check(os.path.exists(os.path.join(build, path)), f'clean kept {path}')

    src, build, pristine, tests = setup(t, 'distclean', in_tree)
    make(t, build, 'distclean')
    if in_tree:
        t.expect_eq(sorted(listing(src) - pristine), ARCHIVES, 'distclean left of the build')
        t.expect_eq(sorted(pristine - listing(src)), [], 'distclean removed of the source')
    else:
        t.expect_eq(sorted(listing(build)), ARCHIVES, 'distclean left of the build directory')
        t.expect_eq(sorted(listing(src) ^ pristine), [], 'distclean changed in the source')

    src, build, pristine, tests = setup(t, 'maintainer-clean', in_tree)
    make(t, build, 'maintainer-clean')
    bootstrapped = {p for p in pristine
                    if any(p == b or p.startswith(b + '/') for b in BOOTSTRAPPED)}
    t.expect_eq(sorted(listing(src) ^ (pristine - bootstrapped)), [],
                'maintainer-clean left the source as before ./bootstrap')
    if not in_tree:
        t.expect_eq(sorted(listing(build)), [], 'maintainer-clean left of the build directory')


@check(ports=['bios'], tags=['build'])
def clean_targets_out_of_tree(t):
    """Out of tree, clean removes all that building, checking, and the test
    targets left, the checks' bytecode caches in the source tree included;
    distclean all but the archives of make dist, and maintainer-clean those
    too, and what ./bootstrap made."""
    clean_targets(t, False)


@check(ports=['bios'], tags=['build'])
def clean_targets_in_tree(t):
    """The same in tree, where distclean leaves the source as it was before
    configure, and maintainer-clean as it was before ./bootstrap."""
    clean_targets(t, True)
