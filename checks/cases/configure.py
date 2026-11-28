import os
import stat
import subprocess

from harness.api import check
from harness.env import SRCDIR, which
from harness.ports import ALL_PORTS

# How configure tells whether CC_FOR_TARGET works for a port, and says why it
# does not, run in a directory of the check's own, with compilers that are
# Clang made to look like others where needed.

# The architecture of each port's Clang target, what configure calls it, and
# its architecture macro, with the value that matters, if any.
PORTS = {
    'bios': ('i686', 'the x86 BIOS port', '__i386__', None),
    'uefi-ia32': ('i686', 'the IA-32 UEFI port', '__i386__', None),
    'uefi-x86-64': ('x86_64', 'the x86-64 UEFI port', '__x86_64__', None),
    'uefi-aarch64': ('aarch64', 'the aarch64 UEFI port', '__aarch64__', None),
    'uefi-riscv64': ('riscv64', 'the riscv64 UEFI port', '__riscv_xlen', '64'),
    'uefi-loongarch64': ('loongarch64', 'the loongarch64 UEFI port', '__loongarch_grlen', '64')
}


def run_configure(t, name, port, **variables):
    """configure's exit status and output, enabling only port, with the
    toolchain variables of the environment, which make check exports, replaced
    by variables."""
    builddir = t.path(name)
    os.makedirs(builddir)
    env = {k: v for k, v in os.environ.items()
           if not k.endswith('_FOR_TARGET') and k not in ('MAKEFLAGS', 'MFLAGS', 'MAKELEVEL')}
    variables.setdefault('CFLAGS_FOR_TARGET', '-O2')
    argv = [os.path.join(SRCDIR, 'configure'), f'--enable-{port}',
            *(f'{k}={v}' for k, v in variables.items())]
    res = subprocess.run(argv, cwd=builddir, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return res.returncode, res.stdout.decode(errors='replace')


def configure(t, name, port, **variables):
    """The error configure stops with, run as run_configure runs it."""
    code, out = run_configure(t, name, port, **variables)
    errors = [line for line in out.splitlines() if line.startswith('configure: error: ')]
    t.require(code != 0 and errors, f'{name}: configure failed with an error: {out}')
    return errors[-1][len('configure: error: '):]


def fake_cc(t, name, banner, target, reject=None):
    """A compiler that prints banner for --version, rejects the argument
    reject, and otherwise runs Clang for target, whatever target it is
    given."""
    path = t.path(name)
    rejecting = ''
    if reject is not None:
        rejecting = (f"        '{reject}')\n"
                     f"            echo \"{name}: error: unrecognized command-line option '$arg'\" >&2\n"
                     f"            exit 1\n"
                     f"            ;;\n")
    with open(path, 'w') as f:
        f.write('#! /bin/sh\n'
                'for arg; do\n'
                '    case "$arg" in\n'
                '        --version)\n'
                f"            echo '{banner}'\n"
                '            exit 0\n'
                '            ;;\n'
                f'{rejecting}'
                '    esac\n'
                'done\n'
                f"exec '{which('clang')}' \"$@\" --target={target}-unknown-none-elf\n")
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)
    return path


@check(ports=ALL_PORTS, tags=['build'])
def configure_wrong_architecture(t):
    """A compiler targeting another architecture than the port's is named as
    such, along with what it targets, whether Clang, given the other target in
    CFLAGS_FOR_TARGET, or GCC, which is also told to be replaced."""
    arch = PORTS[t.port.name][0]
    other = 'riscv64' if t.port.is_x86 else 'x86_64'
    error = configure(t, 'clang', t.port.name, CFLAGS_FOR_TARGET=f'-O2 --target={other}-unknown-none-elf')
    t.expect_eq(error, f'clang targets {other}-unknown-none-elf and not {arch}', 'Clang')
    gcc = fake_cc(t, 'gcc', 'gcc (GCC) 16.2.0', other)
    error = configure(t, 'gcc-build', t.port.name, CC_FOR_TARGET=gcc)
    t.expect_eq(error, f'{gcc} targets {other}-unknown-none-elf and not {arch}: use Clang, '
                f'or a cross compiler for {arch} with TOOLCHAIN_FOR_TARGET', 'GCC')


@check(ports=ALL_PORTS, tags=['build'])
def configure_port_flags_rejected(t):
    """A compiler that rejects a flag the port is built with is said to, with
    its complaint, rather than to target another architecture where the
    port's -m32 or -m64 makes it target the port's."""
    arch, port, _, _ = PORTS[t.port.name]
    arch = {'i686': 'x86_64', 'x86_64': 'i686'}.get(arch, arch)
    gcc = fake_cc(t, 'gcc', 'gcc (GCC) 16.2.0', arch, reject='-fno-lto')
    error = configure(t, 'gcc-build', t.port.name, CC_FOR_TARGET=gcc)
    t.expect_eq(error, f"{gcc} does not take the flags {port} is built with: "
                "gcc: error: unrecognized command-line option '-fno-lto'", 'error')


@check(ports=['bios', 'uefi-ia32'], tags=['build'])
def configure_flags_clash_with_m32(t):
    """CFLAGS_FOR_TARGET that clash with -m32 on an x86-64 compiler are said
    not to go with the port's flags, rather than the compiler to target
    another architecture."""
    port = PORTS[t.port.name][1]
    gcc = fake_cc(t, 'gcc', 'gcc (GCC) 16.2.0', 'x86_64')
    error = configure(t, 'gcc-build', t.port.name, CC_FOR_TARGET=gcc,
                      CFLAGS_FOR_TARGET='-O2 -mcmodel=medium')
    t.expect_eq(error, f"{gcc} does not take the flags {port} is built with: "
                "clang: error: unsupported argument 'medium' to option '-mcmodel=' "
                "for target 'i386-unknown-none-elf'", 'error')


@check(ports=['bios'], tags=['build'])
def configure_compiler_broken(t):
    """A compiler that cannot compile at all, or with the CFLAGS_FOR_TARGET
    given, is said to, with its complaint, Clang naming the target it was
    given."""
    error = configure(t, 'flags', 'bios', CFLAGS_FOR_TARGET='-O2 --no-such-flag')
    t.expect_eq(error, "clang does not work with the given CFLAGS_FOR_TARGET: "
                "clang: error: unknown argument: '--no-such-flag'", 'CFLAGS_FOR_TARGET')
    gcc = fake_cc(t, 'gcc', 'gcc (GCC) 16.2.0', 'i686', reject='-c')
    error = configure(t, 'gcc-build', 'bios', CC_FOR_TARGET=gcc)
    t.expect_eq(error, f"{gcc} does not work: gcc: error: unrecognized command-line option '-c'", 'GCC')
    clang = fake_cc(t, 'clang', 'clang version 23.1.5\nTarget: x86_64-pc-linux-gnu', 'i686', reject='-c')
    error = configure(t, 'clang-build', 'bios', CC_FOR_TARGET=clang)
    t.expect_eq(error, f"{clang} cannot compile for i686-unknown-none-elf: "
                "clang: error: unrecognized command-line option '-c'", 'Clang')


@check(ports=ALL_PORTS, tags=['build'])
def configure_architecture_macro(t):
    """The architecture macro only has to be defined, whatever its value, but
    for one whose value gives the bitness, which has to be the port's."""
    arch, port, macro, value = PORTS[t.port.name]
    code, out = run_configure(t, 'redefined', t.port.name, CFLAGS_FOR_TARGET=f'-O2 -U{macro} -D{macro}=2')
    t.check(f'checking whether clang targets {arch} for {port}... {"no" if value else "yes"}' in out,
            f'{macro} as 2: {out}')
    t.expect_eq(code != 0, value is not None, f'configure failed with {macro} as 2')
