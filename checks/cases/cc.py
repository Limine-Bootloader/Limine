import re

from harness.api import check
from harness.media import HostFile
from harness.qemu import CheckTimeout
from harness.report import Report
from harness.screen import Font
from cases._common import boot_entry, entry, kernel_file, limine_version, read, wait_panic
from cases.chainload import efi_chainload, probe, probe_report, probe_then_limine
from cases.linux import (boot_bzimage, bzimage, check_flat_segments, check_page_tables, check_zero_page,
                         guid_bzimage, hexint, linux_handoff, versioned_bzimage, x86_report)
from cases.menu import BRANDING_ARCH
from cases.multiboot import boot_mb1, mb1_kernel, mb2_kernel
from cases.uefi import UNMAP_HIGH, boot_fbmap, check_fbmap

# Limine in confidential computing guests.

CC_KINDS = ('sev', 'sev-es', 'sev-snp', 'tdx')
# The bits that mark private and shared memory in page table entries: the C-bit
# or the virtual top of memory, and the SHARED bit, the top one of 48 or 52
CC_MARKS = {
    'sev': (1 << 51, 0),
    'sev-es': (1 << 51, 0),
    'sev-snp': (1 << 51, 0),
    'vtom': (0, 1 << 46),
    'tdx': (0, 1 << 47),
    'tdx-52bit': (0, 1 << 51)
}
# Here, all but the framebuffer's mapping is left to a paravisor.
PARAVISOR_KINDS = ('paravisor-snp', 'paravisor-tdx')
PARAVISOR_SHARED_BIT = 1 << 47
# Guests whose registers the host cannot see
STATE_PROTECTED = ('sev-es', 'sev-snp', 'tdx')
# SEV-SNP guests with Secure AVIC or Restricted Injection, and TDs, have no
# xAPIC mode.
X2APIC_ONLY = ('secure-avic', 'restricted-injection', 'tdx', 'tdx-52bit')
# The EFI probe's command for page tables of that many levels, as the firmware
# only uses 4, and the CPU that an SEV guest takes for it
PAGING = {4: ('', None), 5: ('la57', 'EPYC-Genoa')}
CC_NAMES = {'sev': 'SEV', 'sev-es': 'SEV-ES', 'sev-snp': 'SEV-SNP', 'vtom': 'SEV-SNP',
            'secure-avic': 'SEV-SNP', 'restricted-injection': 'SEV-SNP', 'tdx': 'TDX', 'realm': 'CCA Realm',
            'paravisor-snp': 'SEV-SNP', 'paravisor-tdx': 'TDX'}
GOP = '9042a9de-23dc-4a38-96fb-7aded080516a'


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'memory'], each={'kind': CC_KINDS})
def cc_chainload_beside_vga(t, kind):
    """Chainloading works beside a VGA adapter: edk2 fills the memory that
    Limine frees, none of which may be where the adapter answers, as a private
    access there stops a TD."""
    config = 'timeout: 0\n' + entry('Probe', protocol='efi', path='boot():/probe.efi', cmdline='name:inner')
    m = probe_then_limine(t, f'uninstall:{GOP}', config, {'/probe.efi': probe(t)}, cc=kind)
    t.expect_eq(probe_report(t, m)['name'], 'inner', 'the image ran')


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gterm', 'gop'],
       each={'kind': (*CC_KINDS, 'vtom', 'tdx-52bit'), 'display': ('VGA', 'ramfb')})
@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gterm', 'gop'],
       each={'kind': ('sev',), 'display': ('VGA',), 'levels': (5,)})
def cc_framebuffer_mapping(t, kind, display, levels=4):
    """The menu's framebuffer is write-combining shared memory, be it an
    adapter's or, as ramfb's, in the guest's own memory, and the page tables
    that Limine adds are private memory."""
    private, shared = CC_MARKS[kind]
    commands, cpu = PAGING[levels]
    check_fbmap(t, boot_fbmap(t, commands, cc=kind, display_dev=display, cpu=cpu), 'menu', private, shared)


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gterm', 'gop'],
       each={'kind': PARAVISOR_KINDS, 'display': ('VGA',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gterm', 'gop'],
       each={'kind': ('paravisor-tdx',), 'display': ('ramfb',)})
def cc_framebuffer_under_paravisor(t, kind, display):
    """Under a paravisor, the menu's framebuffer alone is mapped with the bit
    that Hyper-V says marks shared memory, unless it is in the guest's own
    memory, as ramfb's is."""
    mark = PARAVISOR_SHARED_BIT if display == 'VGA' else 0
    check_fbmap(t, boot_fbmap(t, cc=kind, display_dev=display), 'menu', fb_mark=mark)


def hyperv_leaves(isolation, interface=0x31237648, privileges=1 << 22):
    """The EFI probe's commands for the leaves by which Hyper-V tells an
    isolated VM of itself (mu_msvm v26.0.80, HvGuestCpuid.h). isolation has the
    type in bits 3 to 0, whether a bit marks shared memory in bit 5, and which
    one in bits 11 to 6."""
    return (f'hostcpuid:40000000:4000000c:0 hostcpuid:40000001:{interface:x}:0 '
            f'hostcpuid:40000003:0:{privileges:x} hostcpuid:4000000c:1:{isolation:x}')


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gop'], each={'lie': ('address-bit', 'inactive')})
def cc_paravisor_bit(t, lie):
    """A framebuffer's mapping takes no mark that addresses of memory have
    among them, which could lead to the guest's own, nor one that Hyper-V does
    not say is in use."""
    isolation = {'address-bit': 28 << 6 | 1 << 5 | 3, 'inactive': 47 << 6 | 3}[lie]
    check_fbmap(t, boot_fbmap(t, hyperv_leaves(isolation)), 'menu')


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gop'], each={'kind': (*CC_KINDS, 'vtom')})
def cc_tables_unmapped(t, kind):
    """The menu's framebuffer is mapped as in cc_framebuffer_mapping where the
    firmware does not map its page tables, too."""
    check_fbmap(t, boot_fbmap(t, 'unmaptables', cc=kind), 'menu', *CC_MARKS[kind])


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'memory', 'paging'], each={'kind': ('sev',)})
def cc_page_table_in_use(t, kind):
    """A page table that Limine has added, and that the firmware has come to
    use, stays allocated once Limine's memory is given back."""
    config = 'timeout: 0.937\n' + entry('Probe', protocol='efi', path='boot():/probe.efi', cmdline='name:inner')
    # The probe's output takes long to draw in such a guest.
    m = probe_then_limine(t, f'{UNMAP_HIGH} unmaptables pagetables name:outer', config, {'/probe.efi': probe(t)},
                          cc=kind, cpu='EPYC-Milan,pdpe1gb=off', memory='2G', machine_opts=['max-ram-below-4g=512M'],
                          display=False)
    r = probe_report(t, m)
    t.expect_eq(r['name'], 'inner', 'the image ran')
    text = m.stream('debugcon').text()
    t.require('K pagetables.page=140000000' in text and 'K pagetables.checked=0' in text, 'a page of the firmware')
    t.expect_eq('K pagetables.free=' in text, False, 'a page table in free memory')


@check(ports=['uefi-x86-64'], tags=['cc', 'uefi'],
       each={'kind': ('sev', 'sev-es', 'sev-snp'), 'lie': ('other-bit', 'address-bit', 'no-sev')})
@check(ports=['uefi-x86-64'], tags=['cc', 'uefi'],
       each={'kind': ('sev',), 'lie': ('other-bit', 'address-bit', 'no-sev'), 'levels': (5,)})
@check(ports=['uefi-x86-64'], tags=['cc', 'uefi'],
       each={'kind': ('sev', 'sev-es', 'sev-snp'), 'lie': ('other-bit', 'no-sev'), 'tables': ('unmapped',)})
def cc_private_bit(t, kind, lie, levels=4, tables='mapped'):
    """Limine goes no further where the host hides SEV, or names another C-bit
    than the firmware's page tables have, be they mapped or not, or one that
    addresses have among them."""
    private, _ = CC_MARKS[kind]
    answer, message = {
        'other-bit': ('1a:6f', f"The firmware's page tables mark private memory by {private:#x}, not {1 << 47:#x}"),
        'address-bit': ('1a:5c', f'Memory is marked by {1 << 28:#x}, which is no single bit above all its addresses'),
        'no-sev': ('0:0', f"The firmware's page tables mark private memory by {private:#x}, not 0x0")
    }[lie]
    commands, cpu = PAGING[levels]
    commands = f'{commands} hostcpuid:8000001f:{answer}' + (' unmaptables' if tables == 'unmapped' else '')
    m = probe_then_limine(t, commands, 'timeout: 0\n', cc=kind, cpu=cpu)
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, f'efi_pt: {message}', 'panic')


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gop'])
def cc_no_guest(t):
    """A machine whose processor supports SEV, as a host's does, is not taken
    for a guest."""
    m = boot_fbmap(t, 'hostcpuid:8000001f:2:33', cpu='qemu64,xlevel=0x8000001f')
    check_fbmap(t, m, 'menu')


@check(ports=['uefi-x86-64'], tags=['cc', 'uefi'], each={'fault': ('two-bits', 'no-msr')})
def cc_vtom_refused(t, fault):
    """Limine goes no further where a virtual top of memory is no single bit of
    addresses, or no MSR tells it."""
    command, message = {
        'two-bits': ('wrmsr:c0010135:300000000000',
                     f'efi_pt: Memory is marked by {3 << 44:#x}, which is no single bit above all its addresses'),
        'no-msr': ('hostcpuid:8000001f:1a:33', 'cc: The guest has a virtual top of memory, but no MSR that tells it')
    }[fault]
    msg, _ = wait_panic(t, probe_then_limine(t, command, 'timeout: 0\n', cc='vtom'))
    t.expect_eq(msg, message, 'panic')


@check(ports=['uefi-x86-64'], tags=['cc', 'chainload', 'gterm', 'gop'],
       each={'says': ('right', 'address-bit', 'inactive', 'not-isolated', 'not-hyperv')})
def cc_vtom_by_hyperv(t, says):
    """Where no MSR tells a virtual top of memory, Limine takes the one that
    Hyper-V says an isolated VM has in use, but nothing that another hypervisor
    says."""
    active = 46 << 6 | 1 << 5 | 2
    leaves = {
        'right': hyperv_leaves(active),
        'address-bit': hyperv_leaves(28 << 6 | 1 << 5 | 2),
        'inactive': hyperv_leaves(46 << 6 | 2),
        'not-isolated': hyperv_leaves(active, privileges=0),
        'not-hyperv': hyperv_leaves(active, interface=0x31237649)
    }[says]
    commands = f'hostcpuid:8000001f:1a:33 {leaves}'
    if says == 'right':
        check_fbmap(t, boot_fbmap(t, commands, cc='vtom'), 'menu', *CC_MARKS['vtom'])
        return
    message = 'cc: The guest has a virtual top of memory, but no MSR that tells it'
    if says == 'address-bit':
        message = f'efi_pt: Memory is marked by {1 << 28:#x}, which is no single bit above all its addresses'
    msg, _ = wait_panic(t, probe_then_limine(t, commands, 'timeout: 0\n', cc='vtom'))
    t.expect_eq(msg, message, 'panic')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux'], each={'kind': ('none', *PARAVISOR_KINDS)})
def cc_efer_in_32bit_mode(t, kind):
    """A kernel that is entered in 32-bit mode finds EFER clear, EFER.NXE
    included, but in a TD under a paravisor, which refuses to have that
    cleared."""
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, 'msr:c0000080', config, {'/bzImage': bzimage(t)}, cc=None if kind == 'none' else kind)
    r = x86_report(t, m)
    firmware = Report(m.stream('debugcon').text(), 'B EFIPROBE')
    t.require(firmware.hex('msr.c0000080') & 1 << 11, 'EFER.NXE set by the firmware')
    t.require('K mode=32' in r.raw, 'entered in 32-bit mode')
    # An SEV-SNP guest finds EFER.SVME set, whatever it writes.
    expected = {'none': 0, 'paravisor-snp': 1 << 12, 'paravisor-tdx': 1 << 11}[kind]
    t.expect_eq(hexint(r, 'reg.efer'), expected, 'EFER')


def numbers(values):
    return [[int(v, 16) for v in value.split()] for value in values]


def memory_maps(r):
    """The entries of a kernel's e820 and EFI memory maps, as (type, base,
    size)."""
    e820 = [(entry, base, size) for base, size, entry in numbers(r.multi['e820'])]
    efi = [(entry, base, pages * 4096) for entry, base, pages in numbers(r.multi['efi.mmap'])]
    return e820, efi


def legacy_range_types(entries):
    """The types of the entries that reach into the legacy range."""
    return {kind for kind, base, size in entries if base < 0x100000 and base + size > 0xa0000}


def check_8259_ports(t, m, expected):
    """The ports of 8259s that the EFI probe has seen Limine get to."""
    text = m.stream('debugcon').text()
    t.require('K hostports=0' in text, 'the EFI probe looks at ports')
    t.expect_eq({int(port, 16) for port in re.findall(r'^K hostport=(\w+)', text, re.M)}, expected, 'ports')


def check_refusal(t, m, message):
    """A panic with the message, which then returns to the menu."""
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, message, 'panic')
    m.press('ret')
    t.wait_text(m, 'ARROWS')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux'], each={'kind': CC_KINDS, 'smp': (1, 4)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux'],
       each={'kind': ('vtom', 'secure-avic', 'restricted-injection', 'tdx-52bit', *PARAVISOR_KINDS), 'smp': (1,)})
def cc_linux_handoff(t, kind, smp):
    """A kernel gets all that it does outside of guests. State-protected guests
    enter it at its 64-bit entry point, those without xAPIC mode stay in x2APIC
    mode, and neither memory map gives away the legacy range, where a private
    access stops a TD."""
    modules = [('/initrd.img', b'initramfs contents ' * 100 + b'z')]
    cmdline = 'console=ttyS0 root=/dev/sda2'
    r = x86_report(t, boot_bzimage(t, 'below4g', cmdline=cmdline, modules=modules, cc=kind, smp=smp))
    is_64bit = kind != 'sev' and kind not in PARAVISOR_KINDS
    t.expect_eq(r['mode'], '64' if is_64bit else '32', 'the entry point taken')
    check_flat_segments(t, r)
    check_zero_page(t, r, cmdline, modules)
    t.expect_eq(hexint(r, 'apic_base') >> 10 & 1, int(kind in X2APIC_ONLY), 'x2APIC mode')
    if is_64bit:
        for part in ('kernel', 'zero_page', 'cmdline'):
            t.expect_eq(hexint(r, f'idmap.{part}'), 0xffffffffffffffff, f'{part} identity mapped')
        check_page_tables(t, r)
        # Reserved, or MMIO in the EFI map, which a kernel that is entered in
        # 32-bit mode does not report
        for name, allowed, entries in zip(('e820', 'EFI'), ({2}, {0, 11}), memory_maps(r)):
            t.expect_eq(legacy_range_types(entries) - allowed, set(),
                        f'other types of the legacy range in the {name} map')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'iommu'],
       each={'kind': ('tdx',), 'device': ('intel-iommu', 'amd-iommu'), 'kernel': ('3.9.0', '6.12.0')})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'iommu'],
       each={'kind': ('none', 'sev', 'sev-es', 'sev-snp'), 'device': ('intel-iommu', 'amd-iommu')})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'iommu'],
       each={'kind': ('sev',), 'device': ('intel-iommu',), 'levels': (5,)})
def cc_linux_iommu(t, kind, device, kernel='3.9.0', levels=4):
    """An IOMMU that is on when boot services are left is off at entry for a
    kernel that is too old to take it over, whatever the firmware maps where
    its registers are (UEFI 2.11 section 2.3.4). Queued invalidation stays on
    in guests, where nothing is written to the queue that the host names."""
    commands, cpu = PAGING[levels]
    commands += ' ebsiommu' + ('' if kind == 'tdx' else ':unmapped')
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage',
                                    cmdline='vtd' if device == 'intel-iommu' else 'amdvi')
    image = versioned_bzimage(t, kernel, 'above4g' if kind in ('none', 'sev') else 'below4g')
    m = probe_then_limine(t, commands, config, {'/bzImage': image}, cc=None if kind == 'none' else kind, cpu=cpu,
                          memory='641M', machine_opts=['max-ram-below-4g=512M'], extra=['-device', device])
    r = x86_report(t, m)
    t.require('K ebsiommu=1' in m.stream('debugcon').text(), 'the IOMMU was on')
    if device == 'amd-iommu':
        # The IOMMU, its event log, and its command buffer
        t.expect_eq(hexint(r, 'amdvi.control'), 0 if kernel == '3.9.0' else 0x1005, 'control register')
        return
    # Translation, queued invalidation, and interrupt remapping
    on = [bit for bit in (31, 26, 25) if hexint(r, 'vtd.gsts') >> bit & 1]
    stay_on = [31, 26, 25] if kernel != '3.9.0' else [26] * (kind != 'none')
    t.expect_eq(on, stay_on, 'bits of the global status')
    if kind != 'none':
        t.expect_eq(hexint(r, 'vtd.queue'), 0, 'the queue')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'iommu', 'memory'], each={'kind': ('sev-snp', 'tdx')})
def cc_linux_tables_unmapped(t, kind):
    """Limine gets to the registers of devices, and to the firmware's GHCB,
    where the firmware does not map its page tables."""
    base, size = 1 << 32, 129 << 20
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage', cmdline='vtd')
    commands = 'ebsignore ' * (kind == 'sev-snp') + 'unmaptables ebsiommu'
    m = probe_then_limine(t, commands, config, {'/bzImage': versioned_bzimage(t, '3.9.0', 'below4g')},
                          cc=kind, memory='641M', machine_opts=['max-ram-below-4g=512M'],
                          extra=['-device', 'intel-iommu'])
    r = x86_report(t, m)
    text = m.stream('debugcon').text()
    t.require('K ebsiommu=1' in text and 'K unmaptables=0' in text, 'the IOMMU was on, and the tables unmapped')
    t.expect_eq(re.findall(r'K unmapped.touched=\w+', text), [], 'what Limine got to that is not mapped')
    t.expect_eq(hexint(r, 'vtd.gsts') >> 31, 0, 'translation')
    e820, _ = memory_maps(r)
    t.expect_eq(runs(types_of_pages(e820, base, size // 4096)), [(0, 1)], 'the memory in the e820 map')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'iommu'],
       each={'kind': ('tdx',), 'address': ('10000000', 'fffffff0')})
def cc_linux_iommu_in_ram(t, kind, address):
    """Limine does not share RAM that the host names as an IOMMU's registers,
    nor go by an address from which they would reach past their page."""
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, f'iommuat:{address}', config, {'/bzImage': versioned_bzimage(t, '3.9.0', 'below4g')},
                          cc=kind, extra=['-device', 'intel-iommu'])
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, f'efi_pt: The host has a device at 0x{address}, where none can be', 'panic')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux'],
       each={'kind': (*STATE_PROTECTED, 'secure-avic', 'restricted-injection')})
def cc_linux_without_64bit_entry(t, kind):
    """A kernel without a 64-bit entry point is refused in state-protected
    guests, and a key then leads back to the menu."""
    m = boot_bzimage(t, 'default', cc=kind)
    check_refusal(t, m, 'linux: Kernel has no 64-bit entry point, which SEV-ES, SEV-SNP, and TDX guests need')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux'], each={'kind': ('sev-es', 'sev-snp')})
def cc_linux_lapic_in_ram(t, kind):
    """Limine does not write to RAM that the host names as the local APIC's
    address."""
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, 'wrmsr:1b:fee00d00 hostmsr:1b:10000d00', config,
                          {'/bzImage': bzimage(t, 'below4g')}, cc=kind)
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, 'efi_pt: The host has a device at 0x10000000, where none can be', 'panic')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux'], each={'kind': ('sev', 'sev-es', 'sev-snp')})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux'], each={'kind': ('sev-es',), 'mapping': ('large-page',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux'], each={'kind': ('sev',), 'mapping': ('huge-page',)})
def cc_linux_lapic_unmapped(t, kind, mapping='none'):
    """The local APIC is taken out of x2APIC mode, and its state restored,
    where the firmware maps nothing at its address, or private memory by a
    large page (UEFI 2.11 section 2.3.4). What else such a page maps stays
    mapped."""
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    suffix = {'none': '', 'large-page': ':large', 'huge-page': ':huge'}[mapping]
    machine = {'machine': 'pc', 'memory': '3500M'} if mapping == 'huge-page' else {}
    m = probe_then_limine(t, f'wrmsr:1b:fee00d00 ebsunmap:fee00000{suffix}', config,
                          {'/bzImage': bzimage(t, 'below4g')}, cc=kind, **machine)
    r = x86_report(t, m)
    t.expect_eq(hexint(r, 'apic_base') >> 10 & 1, 0, 'x2APIC mode')
    t.require('K ebsunmap=1' in m.stream('debugcon').text(), 'nothing was mapped')
    if mapping == 'huge-page':
        t.require(hexint(r, 'reg.esi') >= 3 << 30, f"Limine's memory above 3GiB, here the zero page: {r['reg.esi']}")


@check(ports=['uefi-x86-64'], tags=['cc', 'linux'])
def cc_linux_high_lapic(t):
    """The registers of a local APIC above 4GiB (Intel SDM 325462-093 Vol. 3A,
    13.4.5), where the firmware maps nothing, are mapped before Limine gets to
    them, here to take the APIC out of x2APIC mode, in which the firmware needs
    no mapping. Only QEMU for guests can have it there."""
    base = 1 << 39
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, f'unmap:{base:x}:{base + 4096:x} wrmsr:1b:{base | 0xd00:x}', config,
                          {'/bzImage': bzimage(t)}, cc='paravisor-tdx')
    r = x86_report(t, m)
    t.require('K unmap=0' in m.stream('debugcon').text(), 'the firmware maps nothing there')
    t.expect_eq(hexint(r, 'apic_base'), base | 0x900, 'IA32_APIC_BASE')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux'],
       each={'kind': STATE_PROTECTED, 'machine': ('without-8259s',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux'], each={'kind': ('sev-es',), 'machine': ('with-8259s',)})
def cc_linux_8259s(t, kind, machine):
    """Limine leaves the ports of 8259s alone where the MADT says that there
    are none, as firmware may stop a guest there, and else has them drop what
    they hold."""
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, 'hostports', config, {'/bzImage': bzimage(t, 'below4g')}, cc=kind,
                          machine_opts=['pic=off', 'i8042=off'] if machine == 'without-8259s' else None)
    x86_report(t, m)
    check_8259_ports(t, m, {0x20, 0xa0} if machine == 'with-8259s' else set())


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory', 'paging'],
       each={'kind': (*CC_KINDS, 'vtom', 'tdx-52bit', *PARAVISOR_KINDS), 'beside': ('unmapfree', 'unmaptables')})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory', 'paging'],
       each={'kind': ('sev', 'tdx', 'paravisor-tdx'), 'beside': ('nothing',), 'levels': (5,)})
def cc_linux_page_tables(t, kind, beside, levels=4):
    """What Limine adds to the page tables of firmware that maps little is
    marked as private memory, as kernels entered in 64-bit mode take it to be.
    The firmware's GHCB stays shared, and as it is mapped, here as not
    executable."""
    commands, cpu = PAGING[levels]
    if kind != 'sev':
        cpu = None
    variant = 'above4g' if kind == 'sev' or kind in PARAVISOR_KINDS else 'below4g'
    commands = f'{commands} {UNMAP_HIGH}' + ('' if beside == 'nothing' else f' {beside}')
    if kind in ('sev-es', 'sev-snp'):
        commands += ' ghcbnx'
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, commands, config, {'/bzImage': bzimage(t, variant)}, cc=kind, cpu=cpu, memory='641M',
                          machine_opts=['max-ram-below-4g=512M'])
    r = x86_report(t, m)
    t.require(any(base >= 1 << 32 for _, base, _ in memory_maps(r)[1]), 'memory above 4GiB')
    check_page_tables(t, r, levels)
    ghcb = re.findall(r'K ghcbnx=(\w+)', m.stream('debugcon').text())
    t.expect_eq([int(a, 16) for a in r.multi.get('tables.shared_not_executable', [])], [int(a, 16) for a in ghcb],
                'pages that are shared and not executable')


def runs(types):
    """The runs of like items in a list, as (start, item)."""
    return [(i, item) for i, item in enumerate(types) if i == 0 or types[i - 1] != item]


def types_of_pages(entries, base, count):
    """The types of count pages from base on in a memory map of (type, base,
    size), None where it has none."""
    types = [None] * count
    for memory_type, start, size in entries:
        for page in range(max((start - base) // 4096, 0), min((start + size - base) // 4096, count)):
            types[page] = memory_type
    return types


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('sev-snp', 'tdx', 'tdx-huge-pages'), 'accepted': ('none', 'one-page')})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('vtom', 'svsm'), 'accepted': ('one-page',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('vtom', 'vtom-bit-47'), 'accepted': ('one-page',), 'ghcb': ('shared-address',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('sev-snp', 'vtom', 'vtom-bit-47', 'svsm'), 'accepted': ('none', 'one-page'),
             'host': ('stops-often',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('sev-snp',), 'accepted': ('few-pages',), 'host': ('stops-often',)})
def cc_unaccepted_memory(t, kind, accepted, ghcb='address', host='plain'):
    """A kernel gets the memory that the firmware leaves unaccepted, here above
    4GiB, accepted and usable in both of its memory maps, also where a page of
    it is accepted already, an SVSM has to accept it, the firmware's GHCB is
    mapped by vTOM's bit alone, or the host stops within a request, or for each
    page that it has assigned already (AMD GHCB 56421 rev. 2.04, 4.1.6). The
    pages of 2MiB that the host of a TD maps stay whole."""
    base, size = 1 << 32, 129 << 20
    commands = 'memmap'
    if accepted != 'none' or host == 'stops-often':
        commands += ' ebsignore'
    # The last 1MiB is asked for by pages of 4KiB.
    pages = {'none': (), 'one-page': (0,), 'few-pages': (0, 5, 6, 511, 1022, 128 * 256 + 3)}[accepted]
    accept = 'tdaccept' if kind.startswith('tdx') else 'snpaccept'
    commands += ''.join(f' {accept}:{base + page * 4096:x}' for page in pages)
    if kind == 'svsm':
        commands += ' svsm'
    if ghcb == 'shared-address':
        commands += ' ebsghcb'
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage', cmdline='highpages')
    m = probe_then_limine(t, commands, config, {'/bzImage': bzimage(t, 'below4g')}, cc=kind, memory='641M',
                          machine_opts=['max-ram-below-4g=512M'],
                          cc_props=['page-state-debug=on'] if host == 'stops-often' else None)
    r = x86_report(t, m)
    firmware = probe_report(t, m)
    t.require(f'f {base:x} {size // 4096:x}' in [' '.join(v.split()[:3]) for v in firmware.multi['memmap']],
              'the firmware leaves the memory unaccepted')
    t.require(('K ebsghcb=1' in m.stream('debugcon').text()) == (ghcb == 'shared-address'), 'the address of the GHCB')
    for name, usable, entries in zip(('e820', 'EFI'), (1, 7), memory_maps(r)):
        t.expect_eq(runs(types_of_pages(entries, base, size // 4096)), [(0, usable)], f'the memory in the {name} map')
    t.expect_eq(hexint(r, 'e820.high_pages'), size // 4096, 'pages that work')
    if kind == 'tdx-huge-pages':
        t.expect_eq(hexint(r, 'e820.high_2mib_pages'), 64 if accepted == 'none' else 63, 'pages of 2MiB')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('sev-snp', 'vtom', 'svsm', 'tdx'), 'memory': ('whole', 'cut')})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('sev-snp', 'tdx'), 'memory': ('whole',),
             'image': ('old-version', 'without-version', 'behind-payload')})
def cc_unaccepted_memory_table(t, kind, memory, image='before-payload'):
    """A kernel whose uncompressed part has half of the GUID of the table of
    unaccepted memory gets that table, whatever its version, and accepts the
    memory in it, in units of 2MiB, itself. Limine accepts what is less than a
    unit at either end of a range."""
    base, pages, unit = 1 << 32, 129 << 8, 1 << 9
    # One range of these ends in the unit after the one that it starts in.
    cuts, accepted = {
        'whole': ([], []),
        'cut': ([(0x345, 7), (0x4f5, 1)], [0x200, 0x344, 0x34c, 0x34d, 0x4f6, 0x80ff])
    }[memory]
    commands = [f'mapentry:0:{base + first * 4096:x}:{count:x}' for first, count in cuts] + ['memmap']
    commands += [f'{"tdaccept" if kind == "tdx" else "snpaccept"}:{base + page * 4096:x}' for page in accepted]
    if kind == 'svsm':
        commands.append('svsm')
    versions = {'old-version': '5.14.0', 'without-version': None}
    kernel = versioned_bzimage(t, versions.get(image, '6.12.0'), 'below4g')
    kernel = guid_bzimage(t, 'before-payload' if image in versions else image, kernel)
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage', cmdline='highpages')
    m = probe_then_limine(t, ' '.join(commands), config, {'/bzImage': kernel}, cc=kind, memory='641M',
                          machine_opts=['max-ram-below-4g=512M'])
    r = x86_report(t, m)

    # What is unaccepted, and what is not, by the numbers of pages
    left = types_of_pages([(e[0], e[1], e[2] * 4096) for e in numbers(probe_report(t, m).multi['memmap'])], base, pages)
    t.expect_eq([kind for _, kind in runs(left)], [0xf, 0] * len(cuts) + [0xf], 'what the firmware leaves unaccepted')
    units = [first for first in range(0, pages, unit) if left[first:first + unit] == [0xf] * unit]
    efi, e820 = list(left), [1 if kind == 0xf else 2 for kind in left]
    for page in range(pages):
        if left[page] == 0xf and page // unit * unit not in units:
            efi[page] = 7

    version, unit_size, phys_base, bitmap_size = numbers(r.multi['unaccepted.table'])[0]
    t.expect_eq((version, unit_size, phys_base % unit_size), (1, unit * 4096, 0), 'the fields of the table')
    t.check(phys_base <= base and phys_base + bitmap_size * 8 * unit_size >= base + pages * 4096,
            f'the bitmap has room for all of the memory: {bitmap_size} bytes from {phys_base:#x} on')
    t.expect_eq([(int(u, 16) - base) // 4096 for u in r.multi.get('unaccepted.unit', [])], units, 'units in the table')
    for name, table_type, expected, entries in zip(('e820', 'EFI'), (3, 9), (e820, efi), memory_maps(r)):
        t.expect_eq(runs(types_of_pages(entries, base, pages)), runs(expected), f'the memory in the {name} map')
        t.expect_eq(types_of_pages(entries, hexint(r, 'unaccepted.table_at') & ~0xfff, 1), [table_type],
                    f'the memory of the table in the {name} map')
    t.expect_eq(hexint(r, 'unaccepted.wrong'), 0, 'pages of units that were accepted before, or cannot be')
    t.expect_eq(hexint(r, 'e820.high_pages'), e820.count(1), 'pages that work')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('tdx',), 'image': ('in-payload', 'without-payload', 'payload-outside', 'table-refused'),
             'accepted_by': ('limine',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('sev-snp',), 'image': ('in-payload', 'without-payload', 'payload-outside', 'table-refused'),
             'accepted_by': ('limine', 'firmware')})
def cc_unaccepted_memory_without_table(t, kind, image, accepted_by):
    """All memory is accepted, without a table, for a kernel that has that GUID
    in its compressed part alone, or whose header does not tell what is
    compressed, and where the firmware refuses the table. Firmware for SEV-SNP
    guests accepts it itself when boot services are left, unless a loader asks
    it not to. Where Limine does, the last 1MiB, no whole unit, is an entry of
    its own in the EFI map."""
    commands = []
    if kind == 'sev-snp' and accepted_by == 'limine':
        commands = ['uninstall:c5a010fe-38a7-4531-8a4a-0500d2fd1649', 'ebsignore']
    if image == 'table-refused':
        commands.append('refusetable:d5d1de3c')
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage', cmdline='highpages')
    kernel = read(bzimage(t, 'below4g').path)
    kernel = guid_bzimage(t, 'before-payload' if image == 'table-refused' else image, kernel)
    m = probe_then_limine(t, ' '.join(commands), config, {'/bzImage': kernel}, cc=kind, memory='641M',
                          machine_opts=['max-ram-below-4g=512M'])
    r = x86_report(t, m)
    t.expect_eq(r.multi.get('unaccepted.table', []), [], 'the table of unaccepted memory')
    for name, usable, entries in zip(('e820', 'EFI'), (1, 7), memory_maps(r)):
        t.expect_eq(runs(types_of_pages(entries, 1 << 32, 129 << 8)), [(0, usable)], f'the memory in the {name} map')
    _, efi = memory_maps(r)
    t.expect_eq(len([e for e in efi if e[0] == 7 and e[1] >= 1 << 32]), 1 if accepted_by == 'firmware' else 2,
                'entries of the EFI map for it')
    t.expect_eq(hexint(r, 'e820.high_pages'), 129 << 8, 'pages that work')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'], each={'kind': ('sev-snp',)})
@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'],
       each={'kind': ('sev-snp', 'vtom'), 'address': ('with-mark',)})
def cc_ghcb_elsewhere(t, kind, address='plain'):
    """Limine writes to no private memory that the host has the GHCB MSR name
    (AMD APM 24593 rev. 3.46, 15.35.7), with whatever mark in its address, and
    reserves the memory that it could only accept by the GHCB."""
    base, size = 1 << 32, 128 << 20
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    mark = max(CC_MARKS[kind]) if address == 'with-mark' else 0
    m = probe_then_limine(t, f'ebsignore hostghcb:{mark:x}', config, {'/bzImage': bzimage(t, 'below4g')}, cc=kind,
                          memory='640M', machine_opts=['max-ram-below-4g=512M'])
    m.wait_for('debugcon', '\n', 5, start=m.wait_for('debugcon', 'K hostghcb=', 60))
    t.require('K hostghcb=1' in m.stream('debugcon').text(), 'Limine wrote to the page that the MSR named')
    e820, _ = memory_maps(x86_report(t, m))
    t.expect_eq([e for e in e820 if base <= e[1] < base + size], [(2, base, size)], 'the memory in the e820 map')


def under_svsm(smp):
    """The EFI probe's commands for Limine to run under its SVSM. The firmware
    has no calling areas to start other processors anew by when boot services
    are left, so it is not told of that where there are any."""
    return 'svsm' if smp == 1 else 'ebsignore svsm'


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'], each={'processor': ('incoherent', 'coherent')})
def cc_accepted_memory_evicted(t, processor):
    """Limine reads every page that it accepts, to evict what the host may have
    left in the caches (AMD-SB-3014), unless the processor has COHERENCY_SFW_NO
    (AMD APM 24594 rev. 3.39, E.4.17). The EFI probe's SVSM gives a page back
    to the host, so that reading it stops the guest."""
    page = 0x1004ab000
    # EBX has the bit, and the position of the C-bit.
    ebx = (1 << 31 if processor == 'coherent' else 0) | 51
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, f'ebsignore hostcpuid:8000001f:1a:{ebx:x} svsmloses:{page:x} svsm', config,
                          {'/bzImage': bzimage(t, 'below4g')}, cc='svsm', memory='641M',
                          machine_opts=['max-ram-below-4g=512M'])
    try:
        x86_report(t, m)
        t.expect_eq(processor, 'coherent', 'the processor of a guest that is not stopped')
    except CheckTimeout as stopped:
        t.expect_eq(processor, 'incoherent', f'the processor of a guest that is stopped ({stopped})')
        t.check(f'{page:#x}' in str(stopped), f'the page that it is stopped for: {stopped}')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'], each={'smp': (1, 4)})
def cc_svsm_linux(t, smp):
    """A kernel gets under an SVSM what it does in other SEV-SNP guests. Both
    of its memory maps reserve the SVSM's memory, which the firmware's gives
    away."""
    cmdline = 'console=ttyS0'
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage', cmdline=cmdline)
    m = probe_then_limine(t, under_svsm(smp), config, {'/bzImage': bzimage(t, 'below4g')}, cc='svsm', smp=smp)
    r = x86_report(t, m)
    t.expect_eq(r['mode'], '64', 'the entry point taken')
    check_flat_segments(t, r)
    check_zero_page(t, r, cmdline, [])
    svsm_base, svsm_size, _ = numbers([probe_report(t, m)['svsm']])[0]
    for name, reserved, entries in zip(('e820', 'EFI'), (2, 0), memory_maps(r)):
        found = {kind for kind, base, size in entries if base < svsm_base + svsm_size and base + size > svsm_base}
        t.expect_eq(found, {reserved}, f"the SVSM's memory in the {name} map")


@check(ports=['uefi-x86-64'], tags=['cc', 'multiboot1', 'multiboot2'],
       each={'protocol': ('multiboot1', 'multiboot2'), 'kind': (*CC_KINDS, *PARAVISOR_KINDS)})
def cc_multiboot(t, protocol, kind):
    """Multiboot is refused in every kind of guest, and a key then leads back to
    the menu."""
    kernel = {'multiboot1': mb1_kernel, 'multiboot2': mb2_kernel}[protocol](t)
    m = boot_mb1(t, HostFile(kernel), protocol=protocol, cc=kind)
    check_refusal(t, m, f'{protocol}: Not supported in confidential computing guests ({CC_NAMES[kind]})')


@check(ports=['uefi-x86-64'], tags=['cc', 'multiboot2'])
def cc_multiboot_of_vbs(t):
    """A VM that Hyper-V isolates by itself is not refused."""
    config = 'timeout: 0\n' + entry('Test', protocol='multiboot2', path='boot():/kernel')
    m = probe_then_limine(t, hyperv_leaves(1), config, {'/kernel': HostFile(mb2_kernel(t))})
    m.wait_for('debugcon', 'B MB2-TEST', 60)


@check(ports=['uefi-x86-64'], tags=['cc', 'limine-protocol'],
       each={'kind': (*CC_KINDS, *PARAVISOR_KINDS), 'smp': (1, 4)})
@check(ports=['uefi-aarch64'], tags=['cc', 'limine-protocol'], each={'kind': ('realm',), 'smp': (1, 4)})
def cc_limine_refused(t, kind, smp):
    """The Limine protocol is refused in every kind of guest, and a key then
    leads back to the menu."""
    config = 'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf')
    m, _ = boot_entry(t, config, cc=kind, smp=smp)
    check_refusal(t, m, f'limine: Not supported in confidential computing guests ({CC_NAMES[kind]})')


@check(ports=['uefi-x86-64'], tags=['cc', 'limine-protocol', 'gop'])
def cc_limine_framebuffer_of_vbs(t):
    """A VM that Hyper-V isolates by itself is not refused, and a kernel's page
    tables map the framebuffer alone with the bit that marks shared memory
    there, which the kernel takes for a wrong address."""
    config = 'timeout: 0\n' + entry('Test', path='boot():/kernel.elf')
    m = probe_then_limine(t, hyperv_leaves(47 << 6 | 1 << 5 | 1), config,
                          {'/kernel.elf': HostFile(kernel_file(t, 'full'))}, cpu='qemu64,phys-bits=48')
    r = t.kernel_report(m)
    base = r.hex('framebuffer.address') - r.hex('hhdm.offset')
    t.expect_eq([re.sub(r' region \d+', '', failure) for failure in r.failures],
                [f'hhdm.mapped: framebuffer page {base:x} mapped=1 phys={base | 1 << 47:x} w=1',
                 'hhdm.mappings: see above'], 'what is not mapped at its own address')


@check(ports=['uefi-x86-64'], tags=['cc', 'linux', 'memory'])
def cc_vmpl_without_svsm(t):
    """Outside of VMPL 0 and without an SVSM, Limine cannot accept memory, so
    what the firmware leaves unaccepted is reserved."""
    base, size = 1 << 32, 129 << 20
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage')
    m = probe_then_limine(t, 'ebsignore svsmhidden svsm', config, {'/bzImage': bzimage(t, 'below4g')}, cc='svsm',
                          memory='641M', machine_opts=['max-ram-below-4g=512M'])
    e820, _ = memory_maps(x86_report(t, m))
    t.expect_eq(runs(types_of_pages(e820, base, size // 4096)), [(0, 2)], 'the memory in the e820 map')


@check(ports=['uefi-aarch64'], tags=['cc', 'chainload', 'linux'],
       each={'boot': ('chainload', 'linux')})
def cc_realm(t, boot):
    """An EFI image and a Linux kernel get all in a Realm that they do outside of
    one."""
    {'chainload': efi_chainload, 'linux': linux_handoff}[boot](t, cc='realm')


@check(ports=['uefi-x86-64'], tags=['cc', 'menu'],
       each={'kind': (*CC_KINDS, 'vtom', 'secure-avic', 'restricted-injection', *PARAVISOR_KINDS)})
@check(ports=['uefi-x86-64'], tags=['cc', 'menu'], each={'kind': ('tdx',), 'case': ('own-title',)})
@check(ports=['uefi-aarch64'], tags=['cc', 'menu'],
       each={'kind': ('realm',), 'case': ('acpi', 'device-tree', 'secure-boot')})
def cc_menu_title(t, kind, case=None):
    """The menu's title names the guest, before Secure Boot, and fits on a
    screen of 80 columns, while one of the user's own stays as it is [intent].
    The firmware's ACPI tables, or its device tree where it has none, tell how
    to ask a Realm's monitor."""
    names = [BRANDING_ARCH[t.port.name], CC_NAMES[kind]] + (['Secure Boot'] if case == 'secure-boot' else [])
    title = f'Limine {limine_version(t.env)} ({", ".join(names)})'
    config = 'timeout: no\ninterface_resolution: 640x480\nterm_font_spacing: 0\n' + entry('Test')
    if case == 'own-title':
        title = 'A Custom Brand'
        config = f'interface_branding: {title}\n' + config
    m = probe_then_limine(t, 'fakesb:c' if case == 'secure-boot' else '', config, cc=kind,
                          machine_opts=['acpi=off'] if case == 'device-tree' else None)
    lines = [line.strip() for line in t.wait_text(m, 'ARROWS', font=Font(spacing=0)).lines()]
    t.expect_eq(next(line for line in lines if line), title, 'title')


@check(ports=['uefi-x86-64'], tags=['cc', 'menu'])
def cc_menu_title_of_vbs(t):
    """A VM that Hyper-V isolates by itself, whose type is 1, is no
    confidential computing guest, and the title names none."""
    config = 'timeout: no\ninterface_resolution: 640x480\nterm_font_spacing: 0\n' + entry('Test')
    m = probe_then_limine(t, hyperv_leaves(1), config)
    lines = [line.strip() for line in t.wait_text(m, 'ARROWS', font=Font(spacing=0)).lines()]
    t.expect_eq(next(line for line in lines if line), f'Limine {limine_version(t.env)} (x86-64, UEFI)', 'title')
