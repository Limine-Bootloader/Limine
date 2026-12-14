# LIMINE_PORT_FLAGS(VAR, port, architecture, Clang triple, architecture macro,
#                   architecture flags, C flags, linker flags, checks)
# Sets <VAR>_CFLAGS and <VAR>_LDFLAGS for a port if BUILD_<VAR> enables it, as
# TCH_FLAGS does, placing CFLAGS_FOR_TARGET after the Clang target and before
# the C flags, and LDFLAGS_FOR_TARGET before the linker flags, and runs the
# checks with them.
AC_DEFUN([LIMINE_PORT_FLAGS], [
    $1_CFLAGS=""
    $1_LDFLAGS=""
    AS_IF([test -n "$BUILD_$1"], [TCH_FLAGS($@)])
])

# LIMINE_X86_CHECKS(VAR)
AC_DEFUN([LIMINE_X86_CHECKS], [
    # GNU as 2.22 does not know rdseed.
    TCH_MIN_DRIVER_GNU_AS([$1], [2.23])
    TCH_DRIVER_HAS_COMPILE_FLAG([$1], [-fno-stack-clash-protection])
    TCH_DRIVER_HAS_COMPILE_FLAG([$1], [-fcf-protection=none])
])

# LIMINE_PORTS_FLAGS
# Sets the C and linker flags of each port that is enabled, checking the
# target toolchain with them.
AC_DEFUN([LIMINE_PORTS_FLAGS], [
limine_cflags="m4_normalize([
    -g -Wall -Wextra -Wshadow -Wvla $WERROR_FLAG -std=gnu11 -ffreestanding
    -fno-builtin -fno-exceptions -fno-asynchronous-unwind-tables
    -fno-unwind-tables -fno-common -ffunction-sections -fdata-sections
    -fstack-protector-strong -fno-stack-check -fno-omit-frame-pointer
    -fno-strict-aliasing -fno-lto
])"
limine_ldflags="-nostdlib -z max-page-size=0x1000 -z noexecstack --gc-sections"

# GCC puts the x86 canary in the TLS block by default, and there is no TLS
# here. Clang already uses the global on the bare metal targets.
limine_x86_mflags=""
AS_IF([test "x$TCH_CC_FOR_TARGET_IS_CLANG" = "xno"],
    [limine_x86_mflags="-mstack-protector-guard=global"])

# GCC needs -mno-80387 for interrupt handlers, where only a long double could
# reach the x87.
LIMINE_PORT_FLAGS([BIOS], [the x86 BIOS port], [i686], [i686-unknown-none-elf], [__i386__], [-m32],
    [$limine_cflags -fno-PIC -m32 -march=i686 -mno-80387 -mno-mmx${limine_x86_mflags:+ $limine_x86_mflags}],
    [$limine_ldflags -m elf_i386 -static --build-id=sha1], [
    # LLD 7 takes no symbol map, which is not allocated, among read-only data.
    TCH_LINKER([BIOS], [8])
    LIMINE_X86_CHECKS([BIOS])
    # Some linkers produce a PIE by default, which the BIOS port cannot be
    # linked as.
    TCH_LINKER_HAS_FLAG([BIOS], [-no-pie])
    TCH_TEST_LINK([BIOS], [script])
    # Stage 2 takes the read-only data of its own objects, picked by name,
    # which LLD before 10 does not do for strings that it merges.
    AC_MSG_CHECKING([whether $tch_ld_name keeps merged strings by object for $tch_name])
    printf 'const char *conftest_two(void) { return "conftest two"; }\n' >conftest.s2.c
    printf 'const char *conftest_three(void) { return "conftest three"; }\n' >conftest.s3.c
    cat >conftest_strings.lds <<'CONFTEST_EOF'
SECTIONS {
    .text : { KEEP(*(.text .text.*)) }
    .rodata.two : {
        conftest_two = .;
        *conftest.s2.o(.rodata .rodata.*)
        conftest_two_end = .;
    }
    .rodata.three : { *(.rodata .rodata.*) }
    ASSERT(conftest_two_end - conftest_two >= 13,
        "it puts merged strings elsewhere than the script does")
}
CONFTEST_EOF
    TCH_TEST_LINK_SCRIPT([BIOS], [conftest_strings.lds], [conftest.s2.c conftest.s3.c],
        [it puts merged strings elsewhere])
    # The build makes objects of the build IDs, which it takes out of links,
    # as LLVM objcopy before 8 cannot.
    AC_MSG_CHECKING([whether $OBJCOPY_FOR_TARGET converts as $tch_name needs])
    printf 'id' >conftest.bin
    AS_IF([tch_capture $OBJCOPY_FOR_TARGET -I binary -B i386 -O elf32-i386 \
               conftest.bin conftest.o &&
           tch_capture $OBJCOPY_FOR_TARGET -O binary --only-section=.data \
               conftest.o conftest.out],
        [AS_IF([cmp -s conftest.bin conftest.out],
            [limine_why=""],
            [limine_why="what it converts back differs"])],
        [limine_why="$(tch_why_failed)"])
    rm -f conftest.bin conftest.o conftest.out
    AS_IF([test -z "$limine_why"],
        [AC_MSG_RESULT([yes])],
        [AC_MSG_RESULT([no])
         AC_MSG_ERROR([$OBJCOPY_FOR_TARGET cannot convert as $tch_name needs: $limine_why])])
])

LIMINE_PORT_FLAGS([UEFI_IA32], [the IA-32 UEFI port], [i686], [i686-unknown-none-elf],
    [__i386__], [-m32],
    [$limine_cflags -fPIE -fvisibility=hidden -fshort-wchar -m32 -march=i686 -mno-80387 -mno-mmx -malign-double${limine_x86_mflags:+ $limine_x86_mflags}],
    [$limine_ldflags -m elf_i386 -pie -z text --hash-style=gnu], [
    # LLD 7 takes no symbol map, which is not allocated, among read-only data.
    TCH_LINKER([UEFI_IA32], [8])
    LIMINE_X86_CHECKS([UEFI_IA32])
    TCH_PACK_RELATIVE_RELOCS([UEFI_IA32])
    # Clang below 9 takes -malign-double and ignores it, which lays out every
    # firmware structure with a 64-bit member wrong, so check the alignment
    # rather than the flag.
    TCH_DRIVER_COMPILES_SOURCE([UEFI_IA32], [aligns 64-bit types to 8 bytes],
        [struct s { char c; long long x; }; typedef char t@<:@sizeof(struct s) == 16 ? 1 : -1@:>@;],
        [$CC_FOR_TARGET takes -malign-double, but does not align 64-bit types to 8 bytes])
    TCH_TEST_LINK([UEFI_IA32], [script])
])

LIMINE_PORT_FLAGS([UEFI_X86_64], [the x86-64 UEFI port], [x86_64], [x86_64-unknown-none-elf],
    [__x86_64__], [-m64],
    [$limine_cflags -fPIE -fvisibility=hidden -fshort-wchar -m64 -march=x86-64 -mno-80387 -mno-mmx -mno-sse -mno-red-zone${limine_x86_mflags:+ $limine_x86_mflags}],
    [$limine_ldflags -m elf_x86_64 -pie -z text --hash-style=gnu], [
    # LLD 7 takes no symbol map, which is not allocated, among read-only data.
    TCH_LINKER([UEFI_X86_64], [8])
    LIMINE_X86_CHECKS([UEFI_X86_64])
    TCH_PACK_RELATIVE_RELOCS([UEFI_X86_64])
    # Older GCCs need this for ms_abi calls. Clang has no such flag.
    AS_IF([test "x$TCH_CC_FOR_TARGET_IS_CLANG" = "xno"],
        [UEFI_X86_64_CFLAGS="$UEFI_X86_64_CFLAGS -maccumulate-outgoing-args"])
    TCH_TEST_LINK([UEFI_X86_64], [script])
])

# The UEFI AArch64 binding has x18 left unused (UEFI 2.11 section 2.3.6.4).
# Only the linker can work around Cortex-A53 erratum 843419, so require one
# that can.
LIMINE_PORT_FLAGS([UEFI_AARCH64], [the aarch64 UEFI port], [aarch64], [aarch64-unknown-none-elf],
    [__aarch64__], [],
    [$limine_cflags -fPIE -fvisibility=hidden -fshort-wchar -mcpu=generic -march=armv8-a+nofp+nosimd -mlittle-endian -mcmodel=small -ffixed-x18],
    [$limine_ldflags -m aarch64elf -pie -z text --hash-style=gnu --fix-cortex-a53-843419], [
    # LLD 7 takes no symbol map, which is not allocated, among read-only data.
    TCH_LINKER([UEFI_AARCH64], [8])
    # GNU as 2.37 does not know ICH_HCR_EL2.
    TCH_MIN_DRIVER_GNU_AS([UEFI_AARCH64], [2.38])
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_AARCH64], [-fno-stack-clash-protection])
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_AARCH64], [-mbranch-protection=none])
    # Clang does not take this ABI name.
    AS_IF([test "x$TCH_CC_FOR_TARGET_IS_CLANG" = "xno"],
        [TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_AARCH64], [-mabi=lp64])])
    TCH_PACK_RELATIVE_RELOCS([UEFI_AARCH64])
    TCH_TEST_LINK([UEFI_AARCH64], [script])
])

# The ABI is given first, as the instruction set is checked against it.
LIMINE_PORT_FLAGS([UEFI_RISCV64], [the riscv64 UEFI port], [riscv64], [riscv64-unknown-none-elf],
    [__riscv_xlen 64], [],
    [$limine_cflags -fPIE -fvisibility=hidden -fshort-wchar -mabi=lp64],
    [$limine_ldflags -m elf64lriscv -pie -z text --hash-style=gnu], [
    # LLD 9 misaligns code that is left to linker relaxation to align.
    TCH_LINKER([UEFI_RISCV64], [10])
    # GNU as 2.29 knows satp by its old name, and fails on some alignments.
    TCH_MIN_DRIVER_GNU_AS([UEFI_RISCV64], [2.30])
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_RISCV64], [-fno-stack-clash-protection])
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_RISCV64], [-fcf-protection=none])
    # Name Zicsr and Zifencei only if the compiler knows them, as older ones
    # have them in the base ISA. The whole compile is checked, as the flag is
    # not always named when an instruction set is rejected. GNU as 2.38 and
    # later do not have them there, unless told to follow the ISA spec that
    # did, which older ones do not know of.
    TCH_DRIVER_COMPILES_WITH([UEFI_RISCV64], [-march=rv64imac_zicsr_zifencei],
        [UEFI_RISCV64_CFLAGS="$UEFI_RISCV64_CFLAGS -march=rv64imac"
         TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_RISCV64], [-Wa,-misa-spec=2.2])])
    # Clang called this code model "small" before the ISA's own name.
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_RISCV64], [-mcmodel=medlow],
        [TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_RISCV64], [-mcmodel=small])])
    # UEFI 2.11 section 2.3.7.3 has code assume nothing of unaligned accesses.
    # Compilers without the flag never make them.
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_RISCV64], [-mstrict-align])
    # Keep linker relaxation away from gp, which nothing sets up. Linkers
    # without the flag only use gp if the script defines __global_pointer$.
    TCH_LINKER_HAS_FLAG([UEFI_RISCV64], [--no-relax-gp])
    TCH_PACK_RELATIVE_RELOCS([UEFI_RISCV64])
    # Some linkers misalign or do not link code that is left to linker
    # relaxation to align, so build without relaxation where the test link
    # finds that.
    TCH_TEST_LINK([UEFI_RISCV64], [script], [-Wa,-mno-relax -mno-relax])
])

# -msoft-float, unlike -mfpu=none, also overrides a -mdouble-float or
# -msingle-float in CFLAGS_FOR_TARGET, which take effect wherever they appear.
LIMINE_PORT_FLAGS([UEFI_LOONGARCH64], [the loongarch64 UEFI port], [loongarch64],
    [loongarch64-unknown-none-elf], [__loongarch_grlen 64], [],
    [$limine_cflags -fPIE -fvisibility=hidden -fshort-wchar -mabi=lp64s -march=loongarch64 -msoft-float],
    [$limine_ldflags -m elf64loongarch -pie -z text --hash-style=gnu], [
    TCH_LINKER([UEFI_LOONGARCH64])
    # GNU as 2.39 takes no symbol for an offset.
    TCH_MIN_DRIVER_GNU_AS([UEFI_LOONGARCH64], [2.40])
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_LOONGARCH64], [-fno-stack-clash-protection])
    # Clang 16 takes the soft float flags but still records the double float
    # ABI, which no linker mixes with soft float objects, so read the ABI out
    # of the ELF header it writes.
    TCH_DRIVER_ELF_FLAGS([UEFI_LOONGARCH64], [records the soft float ABI], [*1],
        [$CC_FOR_TARGET takes -mabi=lp64s, but does not record the soft float ABI])
    # Do not go through the GOT for external symbols. Only GCC is checked, as
    # Clang had its flag before the architecture existed.
    AS_IF([test "x$TCH_CC_FOR_TARGET_IS_CLANG" = "xyes"],
        [UEFI_LOONGARCH64_CFLAGS="$UEFI_LOONGARCH64_CFLAGS -fdirect-access-external-data"],
        [TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_LOONGARCH64], [-mdirect-extern-access])])
    # Clang called this code model "small" before the ISA's own name.
    TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_LOONGARCH64], [-mcmodel=normal],
        [TCH_DRIVER_HAS_COMPILE_FLAG([UEFI_LOONGARCH64], [-mcmodel=small])])
    TCH_PACK_RELATIVE_RELOCS([UEFI_LOONGARCH64])
    # Some linkers misalign or do not link code that is left to linker
    # relaxation to align, so build without relaxation where the test link
    # finds that.
    TCH_TEST_LINK([UEFI_LOONGARCH64], [script], [-Wa,-mno-relax -mno-relax])
])
])
