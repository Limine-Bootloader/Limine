AC_PREREQ([2.64])

AC_INIT([Limine], [m4_esyscmd([./version.sh])], [https://github.com/Limine-Bootloader/Limine/issues], [limine], [https://limine-bootloader.org/])

AC_CONFIG_AUX_DIR([build-aux])
AC_CONFIG_MACRO_DIRS([m4 autoconf-toolchain-helper])

SRCDIR="$(cd "$srcdir" && pwd -P)"
BUILDDIR="$(pwd -P)"

# make or config.status misreads each of these. '*', '?', and '[' are patterns,
# which can match another directory. A tab hides changes to headers.
AC_MSG_CHECKING([whether the source and build directory paths are usable])
TCH_PATH_CHARACTER([the source directory path], ["$SRCDIR"],
    ['"' "'" '`' '\' '#' '$' '&' ':' ';' '|' '=' '*' '?' '@<:@' newline], [move the source tree])
TCH_PATH_CHARACTER([the build directory path], ["$BUILDDIR"],
    ["'" '\' '#' '$' '&' ':' ';' '|' '=' '%' '*' '?' '@<:@' tab newline], [use a different build directory])
AC_MSG_RESULT([yes])

# These may refer to each other. make would misread any other '$', a '#', or a
# backslash at the end.
AC_MSG_CHECKING([whether the install directories are usable])
limine_refs='s/\${PACKAGE_TARNAME}//g'
for limine_dir in prefix exec_prefix datarootdir bindir mandir docdir; do
    eval "limine_path=\$$limine_dir"
    limine_path="$(printf '%s/\n' "$limine_path" | sed "$limine_refs")"
    TCH_PATH_CHARACTER([the install directory $limine_dir], ["$limine_path"], ['#' '$' newline],
        [use a plain path, which may refer to \${prefix}, \${exec_prefix}, and \${datarootdir}])
    AS_CASE([$limine_path], [*'\/'],
        [AC_MSG_RESULT([no])
         AC_MSG_ERROR([the install directory $limine_dir ends in a backslash; use a plain path])])
    limine_refs="$limine_refs;s/\\\${$limine_dir}//g"
done
AC_MSG_RESULT([yes])

AC_SUBST([SRCDIR])
AC_SUBST([BUILDDIR])

. "$SRCDIR"/timestamps

AC_SUBST([REGEN_DATE])
AC_SUBST([SOURCE_DATE_EPOCH])
AC_SUBST([SOURCE_DATE_EPOCH_TOUCH])

AC_CANONICAL_HOST

TCH_REL2ABS

: "${CFLAGS=-g -O2 -pipe}"

AC_LANG([C])
AC_PROG_CC
CC="$(tch_rel2abs "$CC")"

AX_PROG_CC_FOR_BUILD
CC_FOR_BUILD="$(tch_rel2abs "$CC_FOR_BUILD")"

werror_state="no"
AC_ARG_ENABLE([werror],
    [AS_HELP_STRING([--enable-werror], [treat warnings as errors])],
    [werror_state="$enableval"])
AS_IF([test "x$werror_state" = "xyes"],
    [WERROR_FLAG="-Werror"],
    [WERROR_FLAG="-Wno-error"])
AC_SUBST([WERROR_FLAG])

# AC_PROG_MKDIR_P and AC_PROG_INSTALL do not quote the path to install-sh.
ac_install_sh='$(INSTALL_SH) -c'
AC_PROG_MKDIR_P
MKDIR_P="$(tch_rel2abs "$MKDIR_P")"
AC_PROG_INSTALL
INSTALL="$(tch_rel2abs "$INSTALL")"
AC_PROG_SED
SED="$(tch_rel2abs "$SED")"
AC_PROG_GREP
GREP="$(tch_rel2abs "$GREP")"
AC_PROG_AWK
AWK="$(tch_rel2abs "$AWK")"

AC_CHECK_PROG([FIND_FOUND], [find], [yes])
AS_IF([test "x$FIND_FOUND" != "xyes"],
    [AC_MSG_ERROR([find not found, please install find before configuring])])

AC_ARG_VAR([STRIP], [strip command])
TCH_GET_PROG([STRIP], [strip], [tool])

AC_CHECK_HEADERS([stdio.h stdlib.h stdint.h stddef.h stdbool.h stdarg.h string.h errno.h inttypes.h limits.h time.h],
    [], [AC_MSG_ERROR([required header not found])])

AC_ARG_VAR([TOOLCHAIN_FOR_TARGET], [alternative toolchain prefix for Limine])

AC_ARG_VAR([CC_FOR_TARGET], [C compiler command for Limine])
AS_IF([test "x${TOOLCHAIN_FOR_TARGET+set}" = "x"],
    [: "${CC_FOR_TARGET=clang}"],
    [: "${CC_FOR_TARGET=${TOOLCHAIN_FOR_TARGET}gcc}"])

AC_ARG_VAR([LD_FOR_TARGET], [linker command for Limine])
AS_IF([test "x${TOOLCHAIN_FOR_TARGET+set}" = "x"],
    [: "${LD_FOR_TARGET=ld.lld}"],
    [: "${LD_FOR_TARGET=${TOOLCHAIN_FOR_TARGET}ld}"])

: "${TOOLCHAIN_FOR_TARGET=llvm-}"

AC_ARG_VAR([OBJCOPY_FOR_TARGET], [objcopy command for Limine])
: "${OBJCOPY_FOR_TARGET=${TOOLCHAIN_FOR_TARGET}objcopy}"
AC_ARG_VAR([OBJDUMP_FOR_TARGET], [objdump command for Limine])
: "${OBJDUMP_FOR_TARGET=${TOOLCHAIN_FOR_TARGET}objdump}"
AC_ARG_VAR([READELF_FOR_TARGET], [readelf command for Limine])
: "${READELF_FOR_TARGET=${TOOLCHAIN_FOR_TARGET}readelf}"

AC_ARG_VAR([NASM], [nasm command for Limine])

TCH_GET_PROG([CC_FOR_TARGET])
TCH_GET_PROG([LD_FOR_TARGET])
TCH_GET_PROG([OBJCOPY_FOR_TARGET])
TCH_GET_PROG([OBJDUMP_FOR_TARGET])
TCH_GET_PROG([READELF_FOR_TARGET])

BUILD_ALL="no"

AC_ARG_ENABLE([all],
    [AS_HELP_STRING([--enable-all], [enable ALL ports and targets])],
    [BUILD_ALL="$enableval"])

# LIMINE_ENABLE(option, VAR, help text, [default])
# Declares --enable-<option>, defaulting to whatever --enable-all selected unless
# a default is given, and leaves the resulting yes/no in BUILD_<VAR>.
AC_DEFUN([LIMINE_ENABLE], [
    BUILD_$2=m4_default([$4], ["$BUILD_ALL"])
    AC_ARG_ENABLE([$1],
        [AS_HELP_STRING([--enable-$1], [$3])],
        [BUILD_$2="$enableval"])
])

# LIMINE_PORT(VAR, make target, [nasm])
# Rewrites the yes/no in BUILD_<VAR> into the make target that builds the port,
# or the empty string when disabled, and notes whether the port needs nasm.
AC_DEFUN([LIMINE_PORT], [
    AS_IF([test "x$BUILD_$1" = "xno"],
        [BUILD_$1=""],
        [BUILD_$1="$2"
         m4_ifnblank([$3], [NEED_NASM=yes])])
    AC_SUBST([BUILD_$1])
])

LIMINE_ENABLE([bios], [BIOS], [enable building the x86 BIOS port])

LIMINE_ENABLE([bios-cd], [BIOS_CD], [enable building the x86 BIOS CD image],
    ["$BUILD_BIOS"])
AC_SUBST([BUILD_BIOS_CD])

LIMINE_ENABLE([bios-pxe], [BIOS_PXE], [enable building the x86 BIOS PXE image],
    ["$BUILD_BIOS"])
AC_SUBST([BUILD_BIOS_PXE])

# The CD and PXE images are artefacts of the BIOS port, so either one drags it in.
AS_IF([test "x$BUILD_BIOS" = "xno"], [
    AS_IF([test "x$BUILD_BIOS_CD" = "xyes" || test "x$BUILD_BIOS_PXE" = "xyes"],
        [BUILD_BIOS="yes"])
])
LIMINE_PORT([BIOS], [limine-bios], [nasm])

LIMINE_ENABLE([uefi-ia32], [UEFI_IA32], [enable building the IA-32 UEFI port])
LIMINE_PORT([UEFI_IA32], [limine-uefi-ia32], [nasm])

LIMINE_ENABLE([uefi-x86-64], [UEFI_X86_64], [enable building the x86-64 UEFI port])
LIMINE_PORT([UEFI_X86_64], [limine-uefi-x86-64], [nasm])

LIMINE_ENABLE([uefi-aarch64], [UEFI_AARCH64], [enable building the aarch64 UEFI port])
LIMINE_PORT([UEFI_AARCH64], [limine-uefi-aarch64])

LIMINE_ENABLE([uefi-riscv64], [UEFI_RISCV64], [enable building the riscv64 UEFI port])
LIMINE_PORT([UEFI_RISCV64], [limine-uefi-riscv64])

LIMINE_ENABLE([uefi-loongarch64], [UEFI_LOONGARCH64], [enable building the loongarch64 UEFI port])
LIMINE_PORT([UEFI_LOONGARCH64], [limine-uefi-loongarch64])

# LIMINE_MTOOLS(what to do if it is missing)
# Older releases cannot make limine-uefi-cd.bin or the disks of make check.
AC_DEFUN([LIMINE_MTOOLS], [
    AC_MSG_CHECKING([for the version of mtools])
    limine_mtools="$(mformat --version 2>/dev/null |
        $SED -n 's/^mformat (GNU mtools) \([[0-9.]]*\).*/\1/p')"
    AC_MSG_RESULT([${limine_mtools:-none}])
    AS_VERSION_COMPARE([${limine_mtools:-0}], [4.0.18], [$1])
])

# limine-uefi-cd.bin is a container for the UEFI ports' binaries, so without one
# it would just be an empty filesystem.
BUILD_ANY_UEFI="no"
AS_IF([test -n "$BUILD_UEFI_IA32$BUILD_UEFI_X86_64$BUILD_UEFI_AARCH64$BUILD_UEFI_RISCV64$BUILD_UEFI_LOONGARCH64"],
    [BUILD_ANY_UEFI="yes"])

UEFI_CD_DEFAULT="$BUILD_ALL"
AS_IF([test "x$BUILD_ANY_UEFI" = "xno"], [UEFI_CD_DEFAULT="no"])

LIMINE_ENABLE([uefi-cd], [UEFI_CD], [enable building limine-uefi-cd.bin],
    ["$UEFI_CD_DEFAULT"])
AS_IF([test "x$BUILD_UEFI_CD" = "xyes"], [
    AC_MSG_CHECKING([whether a UEFI port is enabled for limine-uefi-cd.bin])
    AS_IF([test "x$BUILD_ANY_UEFI" = "xyes"],
        [AC_MSG_RESULT([yes])],
        [AC_MSG_RESULT([no])
         AC_MSG_ERROR([limine-uefi-cd.bin needs at least one UEFI port enabled])])
])
AS_IF([test "x$BUILD_UEFI_CD" != "xno"], [
    LIMINE_MTOOLS([
        AS_IF([test "x$BUILD_UEFI_CD" = "xyes"],
            [AC_MSG_ERROR([mtools 4.0.18 or later not found, install it to build limine-uefi-cd.bin])])
        AC_MSG_WARN([mtools 4.0.18 or later not found, install it to build limine-uefi-cd.bin])
        BUILD_UEFI_CD="no"
    ])
])
AC_SUBST([BUILD_UEFI_CD])

LIMINE_ENABLE([tests], [TESTS], [enable make check and make lint, which --enable-all leaves out], ["no"])
AC_SUBST([BUILD_TESTS])

BORROWED_CFLAGS=""
for cflag in $CFLAGS; do
    AS_CASE([$cflag],
        [-O*|-pipe|-g|-f*-prefix-map*], [BORROWED_CFLAGS="$BORROWED_CFLAGS $cflag"])
done

AC_ARG_VAR([CFLAGS_FOR_TARGET], [C flags for Limine])
: "${CFLAGS_FOR_TARGET=$BORROWED_CFLAGS}"

AC_ARG_VAR([CPPFLAGS_FOR_TARGET], [C preprocessor flags for Limine])
: "${CPPFLAGS_FOR_TARGET=}"

AC_ARG_VAR([LDFLAGS_FOR_TARGET], [linker flags for Limine])
: "${LDFLAGS_FOR_TARGET=}"

AC_ARG_VAR([NASMFLAGS_FOR_TARGET], [nasm flags for Limine])
: "${NASMFLAGS_FOR_TARGET=-g}"

TCH_TOOLCHAIN([CC_FOR_TARGET], [CFLAGS_FOR_TARGET], [LD_FOR_TARGET], [LDFLAGS_FOR_TARGET],
    [use Clang, or a cross compiler for $tch_arch with TOOLCHAIN_FOR_TARGET],
    [OBJCOPY_FOR_TARGET OBJDUMP_FOR_TARGET READELF_FOR_TARGET], [ELF])
AS_IF([test "x$NEED_NASM" = "xyes"], [
    TCH_GET_PROG([NASM], [nasm])
    # With nasm 2.12.02, GNU ld mixes debug relocations into Limine's own, and
    # 2.13 and 2.13.01 warn of negative values without a cause.
    TCH_TOOL([NASM], [Limine], [NASM 2.13.02])
])
# The oldest versions that the build and its dependencies work with.
TCH_COMPILER_VERSION([Limine], [5])
LIMINE_PORTS_FLAGS

AC_ARG_VAR([PYTHON], [Python 3 command for make check and make lint])
AS_IF([test "x$BUILD_TESTS" = "xyes"], [LIMINE_TESTS])
: "${PYTHON:=python3}"

LIMINE_COPYRIGHT=$($GREP Copyright "$SRCDIR/COPYING")
AC_SUBST([LIMINE_COPYRIGHT])

AC_CONFIG_FILES([man/man1/limine.1 GNUmakefile config.h])
AC_OUTPUT
