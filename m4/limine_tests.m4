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
    AS_IF([test -n "$BUILD_BIOS$BUILD_UEFI_IA32$BUILD_UEFI_X86_64"], [LIMINE_TESTS_QEMU([x86_64])])
    AS_IF([test -n "$BUILD_UEFI_AARCH64"], [LIMINE_TESTS_QEMU([aarch64])])
    AS_IF([test -n "$BUILD_UEFI_RISCV64"], [LIMINE_TESTS_QEMU([riscv64])])
    AS_IF([test -n "$BUILD_UEFI_LOONGARCH64"], [LIMINE_TESTS_QEMU([loongarch64])])
    LIMINE_TESTS_LINT
])
