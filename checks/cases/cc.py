from harness.api import check
from harness.report import Report
from cases._common import entry, read, wait_panic
from cases.chainload import probe, probe_report, probe_then_limine
from cases.linux import bzimage, hexint, x86_report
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
# The EFI probe's command for page tables of that many levels, as the firmware
# only uses 4, and the CPU that an SEV guest takes for it
PAGING = {4: ('', None), 5: ('la57', 'EPYC-Genoa')}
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
