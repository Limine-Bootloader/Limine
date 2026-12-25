import os
import shlex
import subprocess

from harness.api import check
from harness.env import SRCDIR


def efi_build_cc():
    cc = shlex.split(os.environ['CC_FOR_BUILD']) + shlex.split(os.environ['CFLAGS_FOR_BUILD'])
    macros = subprocess.check_output(cc + ['-dM', '-E', '-x', 'c', '-'], input=b'')
    if b'#define __i386__ 1' in macros.splitlines():
        cc.append('-malign-double')
    return cc


@check(ports=['bios'], tags=['ci', 'tpm'])
def tpm_log_memory(t):
    """Each log is bounded by its contiguous run of firmware RAM descriptors."""
    exe = t.path('tpm_mem')
    command = efi_build_cc() + [
        '-std=gnu11', '-Wall', '-Wextra', '-Werror',
        '-I', os.path.join(SRCDIR, 'picoefi', 'include'),
        '-I', os.path.join(SRCDIR, 'common'),
        os.path.join(SRCDIR, 'checks', 'sim', 'tpm_mem.c'), '-o', exe,
    ] + shlex.split(os.environ['LDFLAGS_FOR_BUILD'])
    subprocess.run(command, check=True)
    subprocess.run([exe], check=True)


@check(ports=['bios'], tags=['ci'])
def efi_headers_with_linux_macro(t):
    """UEFI interfaces compile with the Linux predefined macro present."""
    source = ('#include <lib/config.h>\n#include <lib/misc.h>\n'
              '#include <lib/tpm.h>\n#include <lib/tpm_mem.h>\n#include <lib/uri.h>\n'
              '#include <protos/chainload.h>\n#include <protos/linux.h>\n')
    command = efi_build_cc() + [
        '-std=gnu11', '-ffreestanding', '-Wall', '-Wextra', '-Wshadow',
        '-Wvla', '-Werror', '-fshort-wchar', '-DUEFI', '-Dlinux=1', '-nostdinc',
        '-I', os.path.join(SRCDIR, 'picoefi', 'include'),
        '-I', os.path.join(SRCDIR, 'common'),
        '-I', os.path.join(SRCDIR, 'common', 'libc-compat'),
        '-I', os.path.join(SRCDIR, 'limine-protocol', 'include'),
        '-I', os.path.join(SRCDIR, 'flanterm', 'src'),
        '-isystem', os.path.join(SRCDIR, 'freestanding-c-hdrs', 'include'),
        '-fsyntax-only', '-x', 'c', '-',
    ]
    result = subprocess.run(command, input=source.encode(), stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    t.check(result.returncode == 0,
            'compiling EFI headers failed:\n' + result.stdout.decode(errors='replace'))
