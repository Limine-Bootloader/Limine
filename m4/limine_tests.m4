# LIMINE_TESTS_QEMU(architecture)
# Checks that the QEMU of an architecture is there, and no older than the
# checks work with.
AC_DEFUN([LIMINE_TESTS_QEMU], [
    AC_MSG_CHECKING([for the version of qemu-system-$1])
    limine_qemu="$(qemu-system-$1 --version 2>/dev/null |
        $SED -n 's/^QEMU emulator version \([[0-9][0-9.]]*\).*/\1/p')"
    AC_MSG_RESULT([${limine_qemu:-none}])
    AS_IF([test -z "$limine_qemu"],
        [AC_MSG_ERROR([qemu-system-$1 not found, install QEMU 9.2 or later for make check])])
    AS_VERSION_COMPARE([$limine_qemu], [9.2],
        [AC_MSG_ERROR([qemu-system-$1 is QEMU $limine_qemu, but make check needs QEMU 9.2 or later])])
])

# LIMINE_TESTS_LINT
# Sets LINT_LACKS to what make lint needs and does not find, which make check
# does without.
AC_DEFUN([LIMINE_TESTS_LINT], [
    AC_MSG_CHECKING([for what make lint lacks])
    LINT_LACKS=""
    AS_IF([$PYTHON -c 'import sys; sys.exit(sys.version_info < (3, 13))' >/dev/null 2>&1],
        [], [LINT_LACKS="$LINT_LACKS, Python 3.13 or later"])
    AS_IF([$PYTHON -c 'import clang.cindex; clang.cindex.Index.create()' >/dev/null 2>&1],
        [], [LINT_LACKS="$LINT_LACKS, the Python bindings of libclang"])
    for limine_prog in clang gcc git llvm-mc; do
        AS_IF([$limine_prog --version >/dev/null 2>&1], [],
            [LINT_LACKS="$LINT_LACKS, $limine_prog"])
    done
    LINT_LACKS="${LINT_LACKS#, }"
    AC_MSG_RESULT([${LINT_LACKS:-nothing}])
    AS_IF([test -n "$LINT_LACKS"],
        [AC_MSG_WARN([make lint will not run without $LINT_LACKS])])
    AC_SUBST([LINT_LACKS])
])

# LIMINE_TESTS_ARCH(VAR, whether it is needed, what is built, architecture,
#                   Clang triple, architecture macro, architecture flags,
#                   C flags, linker flags, checks)
# Sets <VAR>_CFLAGS and <VAR>_LDFLAGS for the programs of an architecture, as
# TCH_FLAGS does, unless the second argument is empty, and runs the checks with
# them.
AC_DEFUN([LIMINE_TESTS_ARCH], [
    $1_CFLAGS=""
    $1_LDFLAGS=""
    AS_IF([test -n "$2"], [TCH_FLAGS([$1], m4_shift2($@))])
])

# LIMINE_TESTS_LINKER(VAR, [minimum LLD version])
AC_DEFUN([LIMINE_TESTS_LINKER], [
    TCH_LINKER([$1], [$2])
    # Some linkers produce a PIE by default, which only the programs whose flags
    # ask for one, after these, are to be.
    TCH_LINKER_HAS_FLAG([$1], [-no-pie])
])

# LIMINE_TESTS_KERNEL_LAYOUTS(VAR, [C flags of shared objects])
# Checks that relocatable kernels and shared objects link, as TCH_TEST_LINK
# does for static ones, and sets <VAR>_RELR_LDFLAGS to what has the linker pack
# relative relocations, or to nothing where it cannot, for the kernel that has
# them to be left out.
AC_DEFUN([LIMINE_TESTS_KERNEL_LAYOUTS], [
    limine_layout_CFLAGS="$$1_CFLAGS -fPIE"
    limine_layout_LDFLAGS="$$1_LDFLAGS"
    TCH_DRIVER_LINKS_WITH([limine_layout], [-pie -z text],
        [AC_MSG_ERROR([$LD_FOR_TARGET cannot link the relocatable kernels of make check])])
    limine_unpacked="$limine_layout_LDFLAGS"
    TCH_PACK_RELATIVE_RELOCS([limine_layout])
    $1_RELR_LDFLAGS="${limine_layout_LDFLAGS#"$limine_unpacked"}"
    AC_SUBST([$1_RELR_LDFLAGS])
    limine_layout_CFLAGS="$$1_CFLAGS -fPIC $2"
    limine_layout_LDFLAGS="$$1_LDFLAGS"
    TCH_DRIVER_LINKS_WITH([limine_layout], [-shared -z text],
        [AC_MSG_ERROR([$LD_FOR_TARGET cannot link the shared object of make check])])
])

# LIMINE_TESTS_EFI(VAR, what is built, architecture, Clang triple,
#                  architecture macro, architecture flags)
# Takes the flags of the port without those given for Limine, which come first.
AC_DEFUN([LIMINE_TESTS_EFI], [
    LIMINE_TESTS_ARCH([TEST_$1], [$BUILD_$1], [$2], [$3], [$4], [$5], [$6],
        [${$1_CFLAGS@%:@*_FOR_TARGET? }], [${$1_LDFLAGS@%:@*_FOR_TARGET? }],
        [TCH_TEST_LINK([TEST_$1], [script])])
])

# LIMINE_TESTS_FLAGS
# Sets the C and linker flags of the programs that make check boots, for each
# architecture that the enabled ports boot them on, checking the target
# toolchain with them. checks/payloads/payloads.mk adds what each program needs
# for being what it is, such as where it is linked.
AC_DEFUN([LIMINE_TESTS_FLAGS], [
# Flags given for Limine must not change the programs that test it.
TEST_CFLAGS="-g -O2 -pipe"
AC_SUBST([TEST_CFLAGS])
TEST_LDFLAGS=""
AC_SUBST([TEST_LDFLAGS])
TCH_TOOLCHAIN([CC_FOR_TARGET], [TEST_CFLAGS], [LD_FOR_TARGET], [TEST_LDFLAGS],
    [use Clang, or a cross compiler for $tch_arch with TOOLCHAIN_FOR_TARGET],
    [OBJCOPY_FOR_TARGET OBJDUMP_FOR_TARGET READELF_FOR_TARGET], [ELF])

# Those of the bootloader, but for two of its warnings, the stack protector,
# whose runtime the programs do not have, the frame pointer, which nothing here
# follows, and a section for each function, as the linker is to drop none.
limine_tests_cflags="m4_normalize([
    -Wall -Wextra $WERROR_FLAG -std=gnu11 -ffreestanding -fno-builtin
    -fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables
    -fno-common -fno-stack-protector -fno-stack-check -fno-strict-aliasing
    -fno-lto
])"
limine_tests_ldflags="-nostdlib -z max-page-size=0x1000 -z noexecstack"

LIMINE_TESTS_ARCH([TEST_X86_64], [$limine_tests_x86], [the x86-64 programs of make check],
    [x86_64], [x86_64-unknown-none-elf], [__x86_64__], [-m64],
    [$limine_tests_cflags -m64 -march=x86-64 -mno-80387 -mno-mmx -mno-sse -mno-red-zone],
    [$limine_tests_ldflags -m elf_x86_64], [
    LIMINE_TESTS_LINKER([TEST_X86_64])
    LIMINE_X86_CHECKS([TEST_X86_64])
    TCH_TEST_LINK([TEST_X86_64], [script])
    LIMINE_TESTS_KERNEL_LAYOUTS([TEST_X86_64])
])

LIMINE_TESTS_ARCH([TEST_I686], [$limine_tests_x86], [the 32-bit x86 programs of make check],
    [i686], [i686-unknown-none-elf], [__i386__], [-m32],
    [$limine_tests_cflags -m32 -march=i686 -mno-80387 -mno-mmx],
    [$limine_tests_ldflags -m elf_i386], [
    LIMINE_TESTS_LINKER([TEST_I686])
    LIMINE_X86_CHECKS([TEST_I686])
    TCH_TEST_LINK([TEST_I686], [script])
])

LIMINE_TESTS_ARCH([TEST_AARCH64], [$BUILD_UEFI_AARCH64], [the aarch64 programs of make check],
    [aarch64], [aarch64-unknown-none-elf], [__aarch64__], [],
    [$limine_tests_cflags -mcpu=generic -march=armv8-a+nofp+nosimd -mlittle-endian -mcmodel=small],
    [$limine_tests_ldflags -m aarch64elf --fix-cortex-a53-843419], [
    LIMINE_TESTS_LINKER([TEST_AARCH64])
    LIMINE_AARCH64_CHECKS([TEST_AARCH64])
    # The kernels count processors atomically, which compilers that know the
    # flag otherwise call functions of their runtime library for.
    TCH_DRIVER_HAS_COMPILE_FLAG([TEST_AARCH64], [-mno-outline-atomics])
    TCH_TEST_LINK([TEST_AARCH64], [script])
    LIMINE_TESTS_KERNEL_LAYOUTS([TEST_AARCH64])
])

LIMINE_TESTS_ARCH([TEST_RISCV64], [$BUILD_UEFI_RISCV64], [the riscv64 programs of make check],
    [riscv64], [riscv64-unknown-none-elf], [__riscv_xlen 64], [],
    [$limine_tests_cflags -mabi=lp64],
    [$limine_tests_ldflags -m elf64lriscv], [
    LIMINE_TESTS_LINKER([TEST_RISCV64], [10])
    # The kernels ask where they are linked, which LLD takes for 0 where it
    # relaxes the absolute addresses of the other code model.
    LIMINE_RISCV64_CHECKS([TEST_RISCV64], [-mcmodel=medany -mcmodel=medium])
    TCH_TEST_LINK([TEST_RISCV64], [script], [-Wa,-mno-relax -mno-relax])
    LIMINE_TESTS_KERNEL_LAYOUTS([TEST_RISCV64])
])

LIMINE_TESTS_ARCH([TEST_LOONGARCH64], [$BUILD_UEFI_LOONGARCH64], [the loongarch64 programs of make check],
    [loongarch64], [loongarch64-unknown-none-elf], [__loongarch_grlen 64], [],
    [$limine_tests_cflags -mabi=lp64s -march=loongarch64 -msoft-float],
    [$limine_tests_ldflags -m elf64loongarch], [
    LIMINE_TESTS_LINKER([TEST_LOONGARCH64])
    LIMINE_LOONGARCH64_CHECKS([TEST_LOONGARCH64])
    TCH_TEST_LINK([TEST_LOONGARCH64], [script], [-Wa,-mno-relax -mno-relax])
    # A shared object finds its global symbols in the dynamic symbol table,
    # through the GOT, which the flags so far have code avoid.
    AS_CASE([" $TEST_LOONGARCH64_CFLAGS "],
        [*" -fdirect-access-external-data "*],
        [TEST_LOONGARCH64_GOT_CFLAGS="-fno-direct-access-external-data"],
        [*" -mdirect-extern-access "*],
        [TEST_LOONGARCH64_GOT_CFLAGS="-mno-direct-extern-access"],
        [TEST_LOONGARCH64_GOT_CFLAGS=""])
    AC_SUBST([TEST_LOONGARCH64_GOT_CFLAGS])
    LIMINE_TESTS_KERNEL_LAYOUTS([TEST_LOONGARCH64], [$TEST_LOONGARCH64_GOT_CFLAGS])
])

LIMINE_TESTS_EFI([UEFI_IA32], [the IA-32 EFI program of make check],
    [i686], [i686-unknown-none-elf], [__i386__], [-m32])
LIMINE_TESTS_EFI([UEFI_X86_64], [the x86-64 EFI program of make check],
    [x86_64], [x86_64-unknown-none-elf], [__x86_64__], [-m64])
LIMINE_TESTS_EFI([UEFI_AARCH64], [the aarch64 EFI program of make check],
    [aarch64], [aarch64-unknown-none-elf], [__aarch64__], [])
LIMINE_TESTS_EFI([UEFI_RISCV64], [the riscv64 EFI program of make check],
    [riscv64], [riscv64-unknown-none-elf], [__riscv_xlen 64], [])
LIMINE_TESTS_EFI([UEFI_LOONGARCH64], [the loongarch64 EFI program of make check],
    [loongarch64], [loongarch64-unknown-none-elf], [__loongarch_grlen 64], [])
])

# LIMINE_TESTS
# Looks for what make check needs on every run for the ports that are enabled,
# and for what make lint needs. What single checks need is left to these, which
# are skipped without it.
AC_DEFUN([LIMINE_TESTS], [
    AS_IF([test -z "$PYTHON"], [AC_CHECK_PROGS([PYTHON], [python3 python], [python3])])
    PYTHON="$(tch_rel2abs "$PYTHON")"
    AC_MSG_CHECKING([whether $PYTHON is Python 3.8 or later])
    AS_IF([$PYTHON -c 'import sys; sys.exit(sys.version_info < (3, 8))' >/dev/null 2>&1],
        [AC_MSG_RESULT([yes])],
        [AC_MSG_RESULT([no])
         AC_MSG_ERROR([$PYTHON is not Python 3.8 or later, which make check needs, set PYTHON to one])])
    AS_IF([test -n "$BUILD_BIOS" || test "x$BUILD_ANY_UEFI" = "xyes"], [
        AC_CHECK_PROG([MFORMAT_FOUND], [mformat], [yes])
        AS_IF([test "x$MFORMAT_FOUND" != "xyes"],
            [AC_MSG_ERROR([mformat not found, install mtools for make check])])
    ])
    limine_tests_x86="$BUILD_BIOS$BUILD_UEFI_IA32$BUILD_UEFI_X86_64"
    AS_IF([test -n "$limine_tests_x86"], [LIMINE_TESTS_QEMU([x86_64])])
    AS_IF([test -n "$BUILD_UEFI_AARCH64"], [LIMINE_TESTS_QEMU([aarch64])])
    AS_IF([test -n "$BUILD_UEFI_RISCV64"], [LIMINE_TESTS_QEMU([riscv64])])
    AS_IF([test -n "$BUILD_UEFI_LOONGARCH64"], [LIMINE_TESTS_QEMU([loongarch64])])
    LIMINE_TESTS_FLAGS
    LIMINE_TESTS_LINT
])
