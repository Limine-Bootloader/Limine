import glob
import os
import re
import shutil
import struct
import subprocess

from harness.api import check
from harness.elf import ElfFile
from harness.env import SRCDIR, which

# What the build makes of Limine's own sources, read from the objects it
# leaves: what a link or a boot only shows where the layout exposes it.

SHF_ALLOC = 0x2
SHF_EXECINSTR = 0x4
STB_GLOBAL = 1
SHN_LORESERVE = 0xff00


def global_data(path):
    """(name, offset, section alignment) of each global symbol an ELF64
    object defines in an allocated section that is not code."""
    with open(path, 'rb') as f:
        e = ElfFile(f.read())
    i = e.sections['.symtab']
    off, size, link = e.field(f'sh_offset{i}'), e.field(f'sh_size{i}'), e.field(f'sh_link{i}')
    strtab = e.field(f'sh_offset{link}')
    for at in range(off, off + size, 24):
        name, info, _, shndx, value, _ = struct.unpack_from('<IBBHQQ', e.data, at)
        if info >> 4 != STB_GLOBAL or not 0 < shndx < SHN_LORESERVE:
            continue
        flags = e.field(f'sh_flags{shndx}')
        if (flags & SHF_ALLOC) != 0 and (flags & SHF_EXECINSTR) == 0:
            yield (e.data[strtab + name:e.data.index(b'\0', strtab + name)].decode(), value,
                   e.field(f'sh_addralign{shndx}'))


@check(ports=['uefi-aarch64', 'uefi-riscv64', 'uefi-loongarch64'], tags=['build'])
def build_assembly_data_aligned(t):
    """Each global datum a port's assembly defines is aligned to 8 bytes, as C
    reaches it directly and loads it at its type's width: on AArch64 with
    relocations that need the address a multiple of that width
    (R_AARCH64_LDST64_ABS_LO12_NC for 64 bits), so that the link fails
    wherever its layout leaves it otherwise, and on RISC-V, built with
    -mstrict-align, and LoongArch with accesses the processor need not
    support unaligned."""
    arch = t.port.arch
    sources = sorted(glob.glob(os.path.join(SRCDIR, 'common', '**', f'*.asm_*{arch}'), recursive=True))
    t.require(sources, f'{arch} assembly sources found')
    builddir = os.path.dirname(t.env.limine_elf(t.port.name))
    for source in sources:
        obj = os.path.splitext(os.path.relpath(source, SRCDIR))[0] + '.o'
        for name, offset, align in global_data(os.path.join(builddir, obj)):
            t.check(offset % 8 == 0 and align >= 8,
                    f'{obj}: {name} at offset {offset:#x} in a section aligned to {align}')


def section_bytes(path, name):
    """The contents of a section of an ELF object."""
    with open(path, 'rb') as f:
        e = ElfFile(f.read())
    _, off, size = e.section(name)
    return e.data[off:off + size]


def riscv_words(code):
    """The 32-bit instructions of RISC-V code, stepping over compressed ones."""
    at = 0
    while at + 2 <= len(code):
        if code[at] & 3 != 3:
            at += 2
            continue
        yield code[at:at + 4]
        at += 4


@check(ports=['uefi-riscv64'], tags=['build'])
def build_riscv_cbo_flush(t):
    """The framebuffer flush, which is encoded by hand as no toolchain before
    Zicbom can assemble it, is what Clang makes of cbo.flush (a0), a0 being
    where the compiler is told to put each address."""
    ref = t.path('cbo.o')
    res = subprocess.run([which('clang'), '--target=riscv64-unknown-none-elf',
                          '-march=rv64i_zicbom', '-c', '-x', 'assembler', '-', '-o', ref],
                         input=b'cbo.flush (a0)\n', stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    t.require(res.returncode == 0, f'clang: {res.stdout.decode(errors="replace")}')
    want = section_bytes(ref, '.text')
    t.require(len(want) == 4, f'cbo.flush (a0) assembled to {want.hex()}')
    obj = os.path.join(os.path.dirname(t.env.limine_elf(t.port.name)), 'common', 'lib', 'fb.o')
    code = section_bytes(obj, '.text.fb_flush_riscv')
    t.check(want in riscv_words(code), f'no {want.hex()} in fb_flush_riscv: {code.hex()}')


# Where PicoEFI keeps the code of each UEFI port's architecture.
PICOEFI_ARCH = {'uefi-ia32': 'ia32', 'uefi-x86-64': 'x86_64', 'uefi-aarch64': 'aarch64',
                'uefi-riscv64': 'riscv64', 'uefi-loongarch64': 'loongarch64'}


@check(ports=list(PICOEFI_ARCH), tags=['build'])
def build_relocator_unprotected(t):
    """PicoEFI's relocator, which runs before the relocations are applied, is
    built without the stack protector, as compilers may reach its guard
    through the GOT, which is not relocated yet, and some linkers leave it
    so: the last stack protector flag that make passes for it turns it off,
    and the object uses none."""
    arch = PICOEFI_ARCH[t.port.name]
    make = os.environ.get('MAKE') or shutil.which('gmake') or 'make'
    env = {k: v for k, v in os.environ.items() if k not in ('MAKEFLAGS', 'MFLAGS', 'MAKELEVEL')}
    res = subprocess.run([make, '-n', '-B', '-C', t.env.builddir, f'common-{t.port.name}'],
                         env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out = res.stdout.decode(errors='replace')
    t.require(res.returncode == 0, f'make -n: {out[-2000:]}')
    commands = [line for line in out.splitlines() if f'picoefi/src/{arch}/reloc.c' in line]
    t.require(commands, f'no command compiles picoefi/src/{arch}/reloc.c: {out[-2000:]}')
    flags = re.findall(r'-f(?:no-)?stack-protector[a-z-]*', commands[0])
    t.check(flags[-1:] == ['-fno-stack-protector'], f'the relocator is built with {flags}')
    builddir = os.path.dirname(t.env.limine_elf(t.port.name))
    obj = os.path.join(builddir, 'picoefi', 'src', arch, 'reloc.o')
    res = subprocess.run([which('llvm-readelf'), '-rsW', obj], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    out = res.stdout.decode(errors='replace')
    t.require(res.returncode == 0, f'llvm-readelf: {out}')
    t.check('__stack_chk' not in out,
            'the relocator uses the stack protector: ' +
            '; '.join(line.strip() for line in out.splitlines() if '__stack_chk' in line))
