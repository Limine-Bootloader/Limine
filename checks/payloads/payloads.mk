# make check-payloads runs this in the source tree, so that only BUILDDIR can
# hold a character that is special to make or the shell.

.SUFFIXES:
.DELETE_ON_ERROR:

override SPACE := $(subst ,, )
override COMMA := ,

override MKESCAPE = $(subst $(SPACE),\ ,$(1))
override SHESCAPE = $(subst ','\'',$(1))

override OUT := $(call MKESCAPE,$(BUILDDIR))
override SH_OUT := '$(call SHESCAPE,$(BUILDDIR))'

override PAYLOADS := checks/payloads
override X86_PORTS := $(filter bios uefi-ia32 uefi-x86-64,$(ENABLED_PORTS))
override LIMINE_ARCHS := $(if $(X86_PORTS),x86_64) \
    $(patsubst uefi-%,%,$(filter uefi-aarch64 uefi-riscv64 uefi-loongarch64,$(ENABLED_PORTS)))
override EFI_ARCHS := $(subst x86-64,x86_64,$(patsubst uefi-%,%,$(filter uefi-%,$(ENABLED_PORTS))))

# configure names the flags after these, as in TEST_X86_64_CFLAGS.
override NAME_ia32 := IA32
override NAME_x86_64 := X86_64
override NAME_aarch64 := AARCH64
override NAME_riscv64 := RISCV64
override NAME_loongarch64 := LOONGARCH64

override CPPFLAGS := -nostdinc -isystem freestanding-c-hdrs/include -MD -MP

override LAYOUT_CFLAGS_static := -fno-PIC
override LAYOUT_CFLAGS_static_x86_64 := -mcmodel=kernel
override LAYOUT_LDFLAGS_static := -static
override LAYOUT_CFLAGS_pie := -fPIE
override LAYOUT_LDFLAGS_pie := -pie -z text
override LAYOUT_CFLAGS_pielow := -fPIE
override LAYOUT_LDFLAGS_pielow := -pie -z text
override LAYOUT_CFLAGS_pierelr := -fPIE
override LAYOUT_LDFLAGS_pierelr := -pie -z text
override LAYOUT_LDFLAGS_pierelr_x86_64 := $(TEST_X86_64_RELR_LDFLAGS)
override LAYOUT_LDFLAGS_pierelr_aarch64 := $(TEST_AARCH64_RELR_LDFLAGS)
override LAYOUT_LDFLAGS_pierelr_riscv64 := $(TEST_RISCV64_RELR_LDFLAGS)
override LAYOUT_LDFLAGS_pierelr_loongarch64 := $(TEST_LOONGARCH64_RELR_LDFLAGS)
override LAYOUT_CFLAGS_shared := -fPIC
override LAYOUT_LDFLAGS_shared := -shared -z text
override LAYOUT_CFLAGS_shared_loongarch64 := $(TEST_LOONGARCH64_GOT_CFLAGS)

override NASM_WARNINGS := -Wall -w-unknown-warning -w-reloc $(WERROR_FLAG)
override NASM_FLAT := $(NASM) -f bin $(NASM_WARNINGS)
# With -g from nasm before 2.16, LLD cannot link the Multiboot 2 kernels.
override NASM_ELF = $(NASM) -f $(1) $(NASM_WARNINGS)

# The highest paging mode in the protocol's numbering, per architecture.
override PAGING_TOP_x86_64 := 1
override PAGING_TOP_aarch64 := 1
override PAGING_TOP_riscv64 := 2
override PAGING_TOP_loongarch64 := 0

# Variant name, layout (static, pie, pielow, pierelr, or shared), extra
# defines. Paging values below that use $(ARCH) are expanded per architecture.
override LIMINE_VARIANTS := \
    full:static: \
    pie:pie: \
    rev0:static:-DTEST_BASE_REVISION=0 \
    rev1:static:-DTEST_BASE_REVISION=1 \
    rev2:static:-DTEST_BASE_REVISION=2 \
    rev3:static:-DTEST_BASE_REVISION=3 \
    rev4:static:-DTEST_BASE_REVISION=4 \
    rev5:static:-DTEST_BASE_REVISION=5 \
    rev7:static:-DTEST_BASE_REVISION=7 \
    norev:static:-DTEST_BASE_REVISION=-1 \
    minimal:static:-DTEST_MINIMAL=1 \
    noentry:static:-DTEST_ENTRY_REQUEST=0 \
    nomp:static:-DTEST_MP_FLAGS=-1 \
    noflanterm:static:-DTEST_FLANTERM_REQUEST=0 \
    noexecfile:static:-DTEST_NO_EXECUTABLE_FILE_REQUEST=1 \
    nokeepiommu:static:-DTEST_KEEP_IOMMU_REQUEST=0 \
    x2apic:static:-DTEST_MP_FLAGS=1 \
    nopaging:static:-DTEST_PAGING_REV=-1 \
    pagingtop:static:-DTEST_PAGING_MODE=TOP,-DTEST_PAGING_MAX=TOP \
    pagingrev0top:static:-DTEST_PAGING_REV=0,-DTEST_PAGING_MODE=TOP \
    pagingonlytop:static:-DTEST_PAGING_MODE=TOP,-DTEST_PAGING_MIN=TOP,-DTEST_PAGING_MAX=TOP \
    pagingbad:static:-DTEST_PAGING_MODE=0,-DTEST_PAGING_MIN=TOP,-DTEST_PAGING_MAX=0 \
    pagingcapped:static:-DTEST_PAGING_MODE=TOP,-DTEST_PAGING_MAX=0 \
    pagingraised:static:-DTEST_PAGING_MODE=0,-DTEST_PAGING_MIN=TOP,-DTEST_PAGING_MAX=TOP \
    im1:static:-DTEST_INTERNAL_MODULES=1 \
    im2:static:-DTEST_INTERNAL_MODULES=2 \
    im3:static:-DTEST_INTERNAL_MODULES=3 \
    im1rev0:static:-DTEST_INTERNAL_MODULES=1,-DTEST_MODULE_REV=0 \
    dupreq:static:-DTEST_DUPLICATE_REQUEST=1 \
    duprev:static:-DTEST_DUPLICATE_BASE_REVISION=1 \
    outside:static:-DTEST_REQUEST_OUTSIDE_MARKERS=1 \
    nomarkers:static:-DTEST_NO_MARKERS=1 \
    stackbig:static:-DTEST_STACK_SIZE=0x100000 \
    stacksmall:static:-DTEST_STACK_SIZE=0x1000 \
    entropy0:static:-DTEST_ENTROPY_COUNT=0 \
    entropybig:static:-DTEST_ENTROPY_COUNT=10000 \
    nodraw:static:-DTEST_DRAW=0 \
    reqs0:static:-DTEST_BASE_REVISION=0,-DTEST_REQS_SECTION=1,-DTEST_DUPLICATE_REQUEST=1 \
    reqs1:static:-DTEST_BASE_REVISION=1,-DTEST_REQS_SECTION=1 \
    reqsmax:static:-DTEST_BASE_REVISION=0,-DTEST_REQS_SECTION=2 \
    piereqs0:pie:-DTEST_BASE_REVISION=0,-DTEST_REQS_SECTION=1,-DTEST_DUPLICATE_REQUEST=1 \
    piealigned:pielow:-DTEST_ALIGNED_DATA=0x10000 \
    pierelr:pierelr: \
    shared:shared:-DTEST_SYMBOLS=1

.PHONY: all
all: limine-kernels efi-probes linux-stubs $(if $(X86_PORTS),multiboot-kernels) \
    $(if $(filter bios,$(ENABLED_PORTS)),bios-payloads)

# Files depend on records of the variables that they use, as in common.mk.
override VARS := CC_FOR_TARGET LD_FOR_TARGET OBJCOPY_FOR_TARGET CPPFLAGS NASM_FLAT NASM_ELF \
    $(foreach v,TEST_I686 $(foreach a,$(LIMINE_ARCHS),TEST_$(NAME_$(a))) \
        $(foreach a,$(EFI_ARCHS),TEST_UEFI_$(NAME_$(a))), \
        $(addprefix $(v)_,CFLAGS LDFLAGS GOT_CFLAGS RELR_LDFLAGS))
override VARSFILES = $(addprefix $(OUT)/vars/,$(1))
override CHANGED_VARS := $(foreach v,$(VARS),$(shell printf '%s\n' '$(call SHESCAPE,$($(v)))' | cmp -s - $(SH_OUT)/vars/$(v) 2>/dev/null || echo $(v)))
.PHONY: FORCE
FORCE:
$(call VARSFILES,$(CHANGED_VARS)): FORCE
$(call VARSFILES,$(VARS)): $(PAYLOADS)/payloads.mk
	@$(MKDIR_P) $(SH_OUT)/vars
	@printf '%s\n' '$(call SHESCAPE,$($(lastword $(subst /, ,$@))))' >'$(call SHESCAPE,$@)'

# $(1) program, $(2) object directory, $(3) flag variable prefix, $(4) linker
# script, $(5) sources, $(6) macros, $(7) C flags, $(8) linker flags
override define program
$$(OUT)/$(2)/%.c.o: %.c
	$$(MKDIR_P) $$(SH_OUT)/$(2)/$$(dir $$*)
	$$(CC_FOR_TARGET) $$($(3)_CFLAGS) $(7) $$(CPPFLAGS) $(6) -c $$< -o $$(SH_OUT)/$(2)/$$*.c.o

$$(OUT)/$(2)/%.S.o: %.S
	$$(MKDIR_P) $$(SH_OUT)/$(2)/$$(dir $$*)
	$$(CC_FOR_TARGET) $$($(3)_CFLAGS) $(7) $$(CPPFLAGS) $(6) -c $$< -o $$(SH_OUT)/$(2)/$$*.S.o

# Without -MT, nasm before 2.16 can crash on a path with two blanks in a row.
$$(OUT)/$(2)/%.asm.o: %.asm
	$$(MKDIR_P) $$(SH_OUT)/$(2)/$$(dir $$*)
	$$(call NASM_ELF,$(if $(filter TEST_I686,$(3)),elf32,elf64)) $(6) -MD $$(SH_OUT)/$(2)/$$*.asm.d -MP \
		-MT '$$(call SHESCAPE,$$(call MKESCAPE,$$@))' $$< \
		-o $$(SH_OUT)/$(2)/$$*.asm.o

# GNU make 3.81 ignores a pattern rule with an escaped space in a prerequisite,
# so the records cannot go in the rules above.
$(patsubst %,$$(OUT)/$(2)/%.o,$(filter-out %.asm,$(5))): \
    $$(call VARSFILES,CC_FOR_TARGET CPPFLAGS $(3)_CFLAGS $(3)_GOT_CFLAGS)
$(patsubst %,$$(OUT)/$(2)/%.o,$(filter %.asm,$(5))): $$(call VARSFILES,NASM_ELF)

$$(OUT)/$(1): $(4) $(patsubst %,$$(OUT)/$(2)/%.o,$(5)) \
    $$(call VARSFILES,LD_FOR_TARGET $(3)_LDFLAGS $(3)_RELR_LDFLAGS)
	$$(LD_FOR_TARGET) $$($(3)_LDFLAGS) $(8) -T '$$(call SHESCAPE,$$<)' \
		$(patsubst %,$$(SH_OUT)/$(2)/%.o,$(5)) -o $$(SH_OUT)/$(1)

override HEADER_DEPS += $(patsubst %,$$(OUT)/$(2)/%.d,$(5))
endef

# $(1) image, $(2) program
override define flat_image
$$(OUT)/$(1): $$(OUT)/$(2) $$(call VARSFILES,OBJCOPY_FOR_TARGET)
	$$(OBJCOPY_FOR_TARGET) -O binary $$(SH_OUT)/$(2) $$(SH_OUT)/$(1)
endef

# $(1) image, $(2) source, $(3) macros
override define nasm_image
$$(OUT)/$(1): $(PAYLOADS)/$(2) $$(call VARSFILES,NASM_FLAT)
	$$(MKDIR_P) $$(SH_OUT)/$(dir $(1))
	$$(NASM_FLAT) $(3) -MD $$(SH_OUT)/$(1).d -MP -MT '$$(call SHESCAPE,$$(call MKESCAPE,$$@))' $$< -o $$(SH_OUT)/$(1)

override HEADER_DEPS += $$(OUT)/$(1).d
endef

$(OUT)/limine/static.ld: override LAYOUT_MACROS := -DBASE=0xffffffff80000000 -DPIE=0
$(OUT)/limine/pie.ld: override LAYOUT_MACROS := -DBASE=0 -DPIE=1
$(OUT)/limine/pielow.ld: override LAYOUT_MACROS := -DBASE=0x3000 -DPIE=1
$(OUT)/limine/static.ld $(OUT)/limine/pie.ld $(OUT)/limine/pielow.ld: \
    $(PAYLOADS)/limine/linker.ld.in $(call VARSFILES,CC_FOR_TARGET)
	$(MKDIR_P) $(SH_OUT)/limine
	$(CC_FOR_TARGET) -E -P -x c -undef $(LAYOUT_MACROS) $< -o '$(call SHESCAPE,$@)'

# $(1) arch, $(2) name, $(3) layout, $(4) defines
override limine_variant = $(eval $(call program,limine/$(1)/$(2).elf,limine/$(1)/$(2),TEST_$(NAME_$(1)), \
    $$(OUT)/limine/$(if $(filter static pielow,$(3)),$(3),pie).ld, \
    $(addprefix $(PAYLOADS)/limine/,kernel.c lib.c fdt.c tpm.c arch_$(1).c entry_$(1).S), \
    -DTEST_VARIANT='"$(2)"' $(subst TOP,$(PAGING_TOP_$(1)),$(subst $(COMMA), ,$(4))), \
    $(LAYOUT_CFLAGS_$(3)) $(LAYOUT_CFLAGS_$(3)_$(1)) -I limine-protocol/include, \
    $(LAYOUT_LDFLAGS_$(3)) $(LAYOUT_LDFLAGS_$(3)_$(1))))

# Not every linker can pack relative relocations.
override VARIANTS_FOR = $(filter-out $(if $(LAYOUT_LDFLAGS_pierelr_$(1)),,pierelr:%),$(LIMINE_VARIANTS))

$(foreach a,$(LIMINE_ARCHS),$(foreach v,$(call VARIANTS_FOR,$(a)),$(call limine_variant,$(a),$(word 1,$(subst :, ,$(v))),$(word 2,$(subst :, ,$(v))),$(word 3,$(subst :, ,$(v))))))

.PHONY: limine-kernels
limine-kernels: $(foreach a,$(LIMINE_ARCHS),$(foreach v,$(call VARIANTS_FOR,$(a)),$(OUT)/limine/$(a)/$(firstword $(subst :, ,$(v))).elf))

# Release tarballs have freestanding-lgrt only as the copy in common/.
override efi_probe = $(eval $(call program,efi/$(1)/efiprobe.elf,efi/$(1),TEST_UEFI_$(NAME_$(1)), \
    picoefi/src/$(1)/link_script.lds, \
    $(addprefix picoefi/src/$(1)/,entry.S reloc.c) $(addprefix $(PAYLOADS)/efi/,efiprobe.c mem.c) \
        $(if $(filter x86_64,$(1)),$(PAYLOADS)/efi/efiprobe_entry.S) \
        common/freestanding-lgrt.s2.c, \
    ,-fno-stack-protector -I picoefi/include,))$(eval $(call flat_image,efi/$(1)/efiprobe.efi,efi/$(1)/efiprobe.elf))

$(foreach a,$(EFI_ARCHS),$(call efi_probe,$(a)))

.PHONY: efi-probes
efi-probes: $(foreach a,$(EFI_ARCHS),$(OUT)/efi/$(a)/efiprobe.efi)

# Linux stand-ins: an Image for each non-x86 architecture. The arm64 one comes
# in two flavours of the header's physical placement flag, the riscv64 one
# also with a header version Limine refuses. Flavour: arch, name, defines.
override LINUX_FLAVOURS := \
    aarch64:default:-DIMAGE_FLAGS=0x2 \
    aarch64:anywhere:-DIMAGE_FLAGS=0xa \
    riscv64:default: \
    riscv64:proto01:-DIMAGE_VERSION=0x1 \
    loongarch64:default:
override LINUX_FLAVOURS := $(filter $(addsuffix :%,$(LIMINE_ARCHS)),$(LINUX_FLAVOURS))

# Images run wherever they are loaded, so they need -fPIE. With the MMU off,
# AArch64 also faults on unaligned accesses.
# $(1) arch, $(2) name, $(3) defines
override linux_stub = $(eval $(call program,linux/$(1)/$(2)/Image.elf,linux/$(1)/$(2),TEST_$(NAME_$(1)), \
    $(PAYLOADS)/linux/stub.ld,$(addprefix $(PAYLOADS)/linux/,head_$(1).S stub.c) \
        $(if $(filter aarch64,$(1)),$(addprefix $(PAYLOADS)/,realm.c realm_smc.S)),$(3), \
    $(if $(filter aarch64,$(1)),-mstrict-align -I $(PAYLOADS)) -fPIE -fvisibility=hidden, \
    -static --defsym=LOAD_OFFSET=0x200000))$(eval $(call flat_image,linux/$(1)/$(2)/Image,linux/$(1)/$(2)/Image.elf))

$(foreach f,$(LINUX_FLAVOURS),$(call linux_stub,$(word 1,$(subst :, ,$(f))),$(word 2,$(subst :, ,$(f))),$(word 3,$(subst :, ,$(f)))))

# The x86 bzImage stand-in: position independent 32-bit and 64-bit builds
# behind the real-mode header. $(1) part, $(2) flag variable prefix, $(3) bits,
# $(4) further sources
override define x86_part
$(call program,linux/x86/part_$(1).elf,linux/x86/part_$(1),$(2),$(PAYLOADS)/linux/x86_part.ld, \
    $(addprefix $(PAYLOADS)/,linux/x86_entry$(3).asm linux/x86_stub.c $(4)),,-fPIE -I $(PAYLOADS),-pie -z text --defsym=PART_BASE=0)

$$(OUT)/linux/x86/part_$(1).bin: $$(OUT)/linux/x86/part_$(1).elf \
    $$(call VARSFILES,OBJCOPY_FOR_TARGET)
	@if $$(READELF_FOR_TARGET) -r $$(SH_OUT)/linux/x86/part_$(1).elf | $$(GREP) -q ' R_'; then \
		echo 'the $(3)-bit stub part needs relocating' >&2; exit 1; fi
	$$(OBJCOPY_FOR_TARGET) -O binary $$(SH_OUT)/linux/x86/part_$(1).elf $$(SH_OUT)/linux/x86/part_$(1).bin
endef

$(eval $(call x86_part,a,TEST_I686,32))
$(eval $(call x86_part,b,TEST_X86_64,64,cc.c cc_entry.S))

# $(1) image, $(2) source, $(3) macros
override define x86_image
# nasm before 2.15 takes only ASCII paths in an incbin, so run it in linux/x86.
$$(OUT)/linux/x86/$(1): $(PAYLOADS)/linux/$(2) $$(call VARSFILES,NASM_FLAT)
	$$(MKDIR_P) $$(SH_OUT)/linux/x86/$(dir $(1))
	src="$$$$(pwd -P)" && cd $$(SH_OUT)/linux/x86 && $$(NASM_FLAT) $(3) "$$$$src"/$$< -o $(1)
endef

$(OUT)/linux/x86/pm.bin: $(OUT)/linux/x86/part_a.bin $(OUT)/linux/x86/part_b.bin
$(eval $(call x86_image,pm.bin,x86_pm.asm,))

# Variant: version, loadflags, xloadflags, relocatable, preferred address,
# initrd_addr_max.
override X86_BZIMAGE_VARIANTS := \
    default:0x020f:0x21:0:1:0x1000000:0x37ffffff \
    nonreloc:0x020f:0x21:0:0:0x1000000:0x37ffffff \
    proto209:0x0209:0x21:0:0:0:0x37ffffff \
    below4g:0x020f:0x21:1:1:0x1000000:0x37ffffff \
    above4g:0x020f:0x21:3:1:0x100000000:0x37ffffff \
    lowinitrd:0x020f:0x21:0:1:0x1000000:0x07ffffff \
    proto201:0x0201:0x21:0:1:0x1000000:0x37ffffff \
    nohigh:0x020f:0x20:0:1:0x1000000:0x37ffffff
override X86_BZIMAGES := $(foreach v,$(X86_BZIMAGE_VARIANTS),$(OUT)/linux/x86/$(firstword $(subst :, ,$(v)))/bzImage)

override x86_bzimage = $(eval $(call x86_image,$(1)/bzImage,x86_head.asm, \
    -DVERSION=$(2) -DLOADFLAGS=$(3) -DXLOADFLAGS=$(4) -DRELOCATABLE=$(5) -DPREF_ADDRESS=$(6) -DINITRD_ADDR_MAX=$(7)))

$(foreach v,$(X86_BZIMAGE_VARIANTS),$(call x86_bzimage,$(word 1,$(subst :, ,$(v))),$(word 2,$(subst :, ,$(v))),$(word 3,$(subst :, ,$(v))),$(word 4,$(subst :, ,$(v))),$(word 5,$(subst :, ,$(v))),$(word 6,$(subst :, ,$(v))),$(word 7,$(subst :, ,$(v)))))
$(X86_BZIMAGES): $(OUT)/linux/x86/pm.bin

.PHONY: linux-stubs
linux-stubs: $(if $(X86_PORTS),$(X86_BZIMAGES)) \
    $(foreach f,$(LINUX_FLAVOURS),$(OUT)/linux/$(word 1,$(subst :, ,$(f)))/$(word 2,$(subst :, ,$(f)))/Image)

# Image, source, macros.
override BIOS_IMAGES := \
    bootrec:bootrec: \
    a20off:a20off: \
    a20off-noint15:a20off:BREAK_INT15 \
    quirk-badedid:quirks:BAD_EDID \
    quirk-baseedid:quirks:BASE_EDID \
    quirk-busydate:quirks:CLOCK_BUSY=1,CLOCK_BUSY_CALLS=2 \
    quirk-busytime:quirks:CLOCK_BUSY=2,CLOCK_BUSY_CALLS=2 \
    quirk-busydateagain:quirks:CLOCK_BUSY=3,CLOCK_BUSY_CALLS=2 \
    quirk-noclock:quirks:CLOCK_BUSY=1,CLOCK_BUSY_CALLS=0xffff \
    quirk-e820:quirks:E820_MAP \
    quirk-rom:quirks:FREE_KIB=0x250 \
    quirk-nofree:quirks:FREE_KIB=0 \
    quirk-lowered:quirks:LOWERED \
    quirk-badreads:quirks:GOOD_READS=63 \
    quirk-badcd:quirks:GOOD_READS=0,FROM_CD,MAX_SECTORS=8 \
    quirk-cx48:quirks:CLEAR_CX=0x48 \
    quirk-cx42:quirks:CLEAR_CX=0x42 \
    quirk-halves:quirks:LOWER_HALVES \
    quirk-halvescd:quirks:LOWER_HALVES,FROM_CD \
    quirk-keyboardoff:quirks:KEYBOARD_OFF \
    quirk-plaincd:quirks:PLAIN_CD,FROM_CD \
    quirk-plaincdhdd:quirks:PLAIN_CD \
    quirk-nosize:quirks:MEDIUM_SIZE=0 \
    quirk-largesize:quirks:MEDIUM_SIZE=1000 \
    quirk-novbe1024:quirks:NO_1024 \
    quirk-oddpitch:quirks:ODD_PITCH \
    quirk-noserial:quirks:NO_SERIAL \
    pxequirk-halves:pxequirks:LOWER_HALVES \
    pxequirk-lowered:pxequirks:LOWERED \
    pxequirk-noreply:pxequirks:NO_REPLY

$(foreach i,$(BIOS_IMAGES),$(eval $(call nasm_image,bios/$(word 1,$(subst :, ,$(i))).bin,bios/$(word 2,$(subst :, ,$(i))).asm,$(addprefix -D,$(subst $(COMMA), ,$(word 3,$(subst :, ,$(i))))))))

.PHONY: bios-payloads
bios-payloads: $(foreach i,$(BIOS_IMAGES),$(OUT)/bios/$(firstword $(subst :, ,$(i))).bin)

# The Multiboot 1 check kernel, in the header flavours the checks need. Variant:
# name, header flags, extra defines. The a.out kludge ones are flat binaries.
override MB1_VARIANTS := \
    elf:0x2: \
    video:0x6:-DMODE_TYPE=0,-DWIDTH=800,-DHEIGHT=600,-DDEPTH=32 \
    text:0x6:-DMODE_TYPE=1,-DWIDTH=80,-DHEIGHT=25,-DDEPTH=0 \
    align:0x3: \
    pic:0x2:-DPIC_TEST \
    aout:0x10002:-DAOUT \
    aoutwhole:0x10002:-DAOUT,-DAOUT_WHOLE_FILE

# $(1) name, $(2) header flags, $(3) defines
override mb1_kernel = $(eval $(call program,multiboot/mb1/$(1)/kernel.elf,multiboot/mb1/$(1),TEST_I686, \
    $(PAYLOADS)/multiboot/mb.ld,$(addprefix $(PAYLOADS)/multiboot/,mb1_head.asm mb1.c mbio.c mb_idt.asm), \
    -DFLAGS=$(2) $(subst $(COMMA), ,$(3)),-fno-PIC,-static))$(eval $(call flat_image,multiboot/mb1/$(1)/kernel.bin,multiboot/mb1/$(1)/kernel.elf))

$(foreach v,$(MB1_VARIANTS),$(call mb1_kernel,$(word 1,$(subst :, ,$(v))),$(word 2,$(subst :, ,$(v))),$(word 3,$(subst :, ,$(v)))))

$(eval $(call program,multiboot/mb1/probe/kernel.elf,multiboot/mb1/probe,TEST_I686,$(PAYLOADS)/multiboot/mb.ld,$(PAYLOADS)/multiboot/mb1_probe.asm,,,-static))

override MB1_HEADER_OFFSETS := 8160 8164 8180 8184 8192

$(foreach o,$(MB1_HEADER_OFFSETS),$(eval $(call nasm_image,multiboot/mb1/hdr$(o).bin,multiboot/mb1_flat.asm,-DHEADER_OFFSET=$(o))))

# The Multiboot 2 check kernel: position independent code, linked at 3MiB like
# the Multiboot 1 one, which the relocatable header tag can move. Only the
# header, and the debug information, may hold absolute addresses. Variant:
# name, defines.
override MB2_VARIANTS := \
    elf: \
    infoopt:-DINFO_FLAGS=1 \
    fb:-DFB,-DWIDTH=800,-DHEIGHT=600,-DDEPTH=32 \
    text:-DCONSOLE=3,-DNO_FB_REQUEST \
    modalign:-DMODULE_ALIGN \
    aout:-DADDRESS,-DLOAD_ADDR=__load_start,-DLOAD_END=__load_end \
    aoutm1:-DADDRESS,-DLOAD_ADDR=0xffffffff,-DLOAD_END=0 \
    reloclow:-DRELOC,-DRELOC_MIN=0x400000,-DRELOC_MAX=0x1000000,-DRELOC_ALIGN=0x200000,-DRELOC_PREF=1 \
    relochigh:-DRELOC,-DRELOC_MIN=0x400000,-DRELOC_MAX=0x1000000,-DRELOC_ALIGN=0x200000,-DRELOC_PREF=2 \
    reloczero:-DINFO_FLAGS=1,-DRELOC,-DRELOC_MIN=0,-DRELOC_MAX=0x1000000,-DRELOC_ALIGN=0x1000,-DRELOC_PREF=1 \
    reloczeronone:-DINFO_FLAGS=1,-DRELOC,-DRELOC_MIN=0,-DRELOC_MAX=0x1000000,-DRELOC_ALIGN=0x1000,-DRELOC_PREF=0 \
    efibs:-DEFI_BS=1 \
    efibsreq:-DEFI_BS=0

# $(1) name, $(2) defines
override define mb2_kernel
$(call program,multiboot/mb2/$(1)/relocs.elf,multiboot/mb2/$(1),TEST_I686,$(PAYLOADS)/multiboot/mb.ld, \
    $(addprefix $(PAYLOADS)/multiboot/,mb2_head.asm mb2.c mbio.c),$(subst $(COMMA), ,$(2)), \
    -fPIE -fvisibility=hidden,-static --emit-relocs)

$$(OUT)/multiboot/mb2/$(1)/kernel.elf: $$(OUT)/multiboot/mb2/$(1)/relocs.elf \
    $$(call VARSFILES,OBJCOPY_FOR_TARGET)
	@$$(READELF_FOR_TARGET) -r $$(SH_OUT)/multiboot/mb2/$(1)/relocs.elf | $$(AWK) '/^Relocation section/ { sec = $$$$3 } \
		/R_386_32 |R_386_GOT32/ && sec !~ /multiboot|debug/ { bad = 1 } END { exit bad }' \
		|| { echo 'the Multiboot 2 kernel holds an absolute address' >&2; exit 1; }
	$$(OBJCOPY_FOR_TARGET) --wildcard --remove-section='.rel.*' $$(SH_OUT)/multiboot/mb2/$(1)/relocs.elf \
		$$(SH_OUT)/multiboot/mb2/$(1)/kernel.elf

$(call flat_image,multiboot/mb2/$(1)/kernel.bin,multiboot/mb2/$(1)/kernel.elf)
endef

$(foreach v,$(MB2_VARIANTS),$(eval $(call mb2_kernel,$(word 1,$(subst :, ,$(v))),$(word 2,$(subst :, ,$(v))))))

override MB2_HEADER_OFFSETS := 32704 32712 32752 32760 32768

$(foreach o,$(MB2_HEADER_OFFSETS),$(eval $(call nasm_image,multiboot/mb2/hdr$(o).bin,multiboot/mb2_flat.asm,-DHEADER_OFFSET=$(o))))

.PHONY: multiboot-kernels
multiboot-kernels: $(OUT)/multiboot/mb1/probe/kernel.elf \
    $(foreach v,$(MB1_VARIANTS),$(addprefix $(OUT)/multiboot/mb1/$(firstword $(subst :, ,$(v)))/,kernel.elf kernel.bin)) \
    $(foreach v,$(MB2_VARIANTS),$(addprefix $(OUT)/multiboot/mb2/$(firstword $(subst :, ,$(v)))/,kernel.elf kernel.bin)) \
    $(foreach o,$(MB1_HEADER_OFFSETS),$(OUT)/multiboot/mb1/hdr$(o).bin) \
    $(foreach o,$(MB2_HEADER_OFFSETS),$(OUT)/multiboot/mb2/hdr$(o).bin)

-include $(HEADER_DEPS)
