import re

from harness.api import check
from harness.media import HostFile
from harness.ports import UEFI_PORTS
from harness.report import fnv1a
from cases._common import check_report_clean, entry, kernel_file
from cases.chainload import probe_then_limine

# Graphics output the way QEMU's display devices never offer it, through
# GOPs the EFI probe installs over plain memory before it starts Limine: in
# the probe's modes (payloads/efi/efiprobe.c), 640x480 RGB 5:6:5 by bit masks,
# 800x600 8-bit RGB, others blank-masked, blit-only, or with a pitch below
# their width, and an EDID that prefers 800x600. Two such GOPs share their
# memory.

# The probe's FAKEGOP_ flags.
FAKEGOP_NOT_STARTED = 0x1
FAKEGOP_MODE1_FAILS = 0x2
FAKEGOP_BS_DATA = 0x4
FAKEGOP_NO_DISPLAY = 0x8
FAKEGOP_NO_MODES = 0x10
FAKEGOP_MODE1_UNWRITTEN = 0x20
FAKEGOP_MODE1_CURRENT = 0x40
FAKEGOP_EDID_DISCOVERED = 0x80
FAKEGOP_EDID_ACTIVE_EMPTY = 0x100
FAKEGOP_DISPLAY_LAST = 0x200
FAKEGOP_EDID_BAD_CHECKSUM = 0x400
FAKEGOP_EDID_BAD_HEADER = 0x800
FAKEGOP_SHARED_PAGE = 0x1000
FAKEGOP_EDID_HUGE = 0x2000
FAKEGOP_EDID_TORN = 0x4000


def boot_fake_gop(t, extra=''):
    m = probe_then_limine(t, 'name:fakegop fakegop:2',
                          'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x', extra=extra),
                          {'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))})
    r = t.kernel_report(m)
    check_report_clean(t, r)
    m.stop()
    return r


def fake_edid():
    """The probe's EDID: a header, version 1.3, a first detailed timing of
    800x600, and an extension block."""
    edid = bytearray(128)
    edid[0:8] = b'\0\xff\xff\xff\xff\xff\xff\0'
    edid[18:20] = b'\x01\x03'
    edid[54:62] = bytes((0x64, 0x19, 0x20, 0x00, 0x30, 0x58, 0x00, 0x20))
    edid[126] = 1
    edid[127] = -sum(edid) & 0xff
    return bytes(edid) + b'\x02\x03\x04' + bytes(124) + b'\xf7'


def fake_framebuffer(t, r):
    sizes, hashes = r.multi.get('framebuffer.edid_size', []), r.multi.get('framebuffer.edid_hash', [])
    t.check(len(sizes) == 2 and sizes[1] == '256' and fnv1a(fake_edid()) in hashes,
            f'[spec] the fake framebuffer\'s EDID passed on: sizes {sizes}')
    t.expect_eq(r.int('framebuffer.count'), 2, "the firmware's framebuffer and one fake: the second fake, "
                                               'over the same memory, left out')
    return r['framebuffer.1']


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop'])
def gop_pixel_formats(t):
    """Without a resolution asked for, the EDID's preferred one is taken; a
    resolution names the mode, its pixel format becoming the framebuffer's
    masks (UEFI 2.11 12.9: 8-bit RGB has red in the lowest byte, a bit mask
    format its masks); modes without a usable format or pitch are passed
    over [spec]."""
    fb = fake_framebuffer(t, boot_fake_gop(t))
    t.expect_eq(fb, '800x600x32 pitch=3200 model=1 r=8:0 g=8:8 b=8:16', 'the EDID mode, 8-bit RGB')
    fb = fake_framebuffer(t, boot_fake_gop(t, 'resolution: 640x480x16'))
    t.expect_eq(fb, '640x480x16 pitch=1280 model=1 r=5:11 g=6:5 b=5:0', 'RGB 5:6:5 by masks')
    fb = fake_framebuffer(t, boot_fake_gop(t, 'resolution: 320x200x16'))
    t.expect_eq(fb, '320x200x16 pitch=640 model=1 r=5:10 g=5:5 b=5:0', '5:5:5 with a reserved bit: 16 bits')


def fakegop(flags):
    """The probe's command for its two GOPs, which takes flags in hex."""
    return f'fakegop:2:{flags:x}'


def boot_fake_gop_only(t, flags, extra=''):
    """The probe's two GOPs alone, the machine having no display of its own."""
    m = probe_then_limine(t, fakegop(flags),
                          'timeout: 0\n' + entry('Test', path='boot():/boot/kernel.elf', cmdline='x', extra=extra),
                          {'/boot/kernel.elf': HostFile(kernel_file(t, 'full'))}, display=False)
    r = t.kernel_report(m)
    check_report_clean(t, r)
    m.stop()
    return r


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop', 'hostile'])
def gop_not_started_or_refusing(t):
    """[intent] A GOP whose QueryMode() says EFI_NOT_STARTED, as some
    firmware's did until SetMode() was called, is started in its first mode
    where no framebuffer was found before it, and passed over otherwise; a
    mode SetMode() refuses is passed over for another."""
    r = boot_fake_gop_only(t, FAKEGOP_NOT_STARTED)
    t.expect_eq(r.int('framebuffer.count'), 1, 'one framebuffer: the first GOP started, the second passed over')
    t.expect_eq(r['framebuffer.0'], '800x600x32 pitch=3200 model=1 r=8:0 g=8:8 b=8:16', 'the EDID mode, once started')
    r = boot_fake_gop_only(t, FAKEGOP_MODE1_FAILS)
    fb = r.get('framebuffer.0', '')
    t.check(r.int('framebuffer.count') == 1 and fb and not fb.startswith('800x600'),
            f'the EDID mode refused, another taken: {fb}')


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop'])
def gop_framebuffers_sharing_page(t):
    """Two framebuffers with a 4KiB page in common, one of them mapped there by
    a 2MiB page, are both mapped whole."""
    r = boot_fake_gop_only(t, FAKEGOP_SHARED_PAGE, 'resolution: 1280x800')
    t.expect_eq([fb.split()[0] for fb in r.indexed('framebuffer')], ['1280x800x32'] * 2, 'the framebuffers')


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop', 'hostile'])
def gop_edid_discovered_only(t):
    """[intent] Where firmware has no active EDID for a display, or an empty
    one, the discovered EDID gives the mode, and is passed on."""
    for what, flags in (('no active EDID', FAKEGOP_EDID_DISCOVERED),
                        ('an empty one', FAKEGOP_EDID_DISCOVERED | FAKEGOP_EDID_ACTIVE_EMPTY)):
        r = boot_fake_gop_only(t, flags)
        t.expect_eq(r['framebuffer.0'], '800x600x32 pitch=3200 model=1 r=8:0 g=8:8 b=8:16', f'{what}: the EDID mode')
        t.expect_eq(r['framebuffer.edid_hash'], fnv1a(fake_edid()), f'{what}: the EDID passed on')


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop', 'hostile'])
def gop_edid_spoilt(t):
    """[intent] An EDID whose checksum is wrong still gives the mode, and is
    passed on as it is; one without the fixed header does neither."""
    r = boot_fake_gop_only(t, FAKEGOP_EDID_BAD_CHECKSUM)
    t.expect_eq(r['framebuffer.0'], '800x600x32 pitch=3200 model=1 r=8:0 g=8:8 b=8:16', 'wrong checksum: the EDID mode')
    edid = bytearray(fake_edid())
    edid[127] = (edid[127] + 1) & 0xff
    t.expect_eq(r.get('framebuffer.edid_hash'), fnv1a(bytes(edid)), 'wrong checksum: the EDID passed on')
    r = boot_fake_gop_only(t, FAKEGOP_EDID_BAD_HEADER)
    t.expect_eq(r['framebuffer.0'].split()[0], '640x480x16', 'wrong header: the current mode')
    t.expect_eq(r.int('framebuffer.edid_size'), 0, 'wrong header: no EDID passed on')


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop', 'hostile'],
       each={'size': ('huge', 'torn')})
def gop_edid_size_wrong(t, size):
    """[intent] Of an EDID with a size that none has, too large or no whole number
    of blocks, the base block is used, and passed on."""
    r = boot_fake_gop_only(t, FAKEGOP_EDID_HUGE if size == 'huge' else FAKEGOP_EDID_TORN)
    t.expect_eq(r['framebuffer.0'], '800x600x32 pitch=3200 model=1 r=8:0 g=8:8 b=8:16', 'the EDID mode')
    t.expect_eq((r.int('framebuffer.edid_size'), r['framebuffer.edid_hash']), (128, fnv1a(fake_edid()[:128])),
                'the EDID passed on')


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop', 'hostile'])
def gop_without_device_path_last(t):
    """[intent] A GOP on a handle without a device path, no display's own, is
    listed before the display's, over the same framebuffer: the latter still
    is the one taken, with its EDID, as Hyper has it."""
    r = boot_fake_gop_only(t, FAKEGOP_DISPLAY_LAST)
    t.expect_eq(r['framebuffer.0'], '800x600x32 pitch=3200 model=1 r=8:0 g=8:8 b=8:16', "the display's EDID mode")
    t.expect_eq(r['framebuffer.edid_hash'], fnv1a(fake_edid()), "the display's EDID passed on")


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop', 'hostile'])
def gop_framebuffer_in_boot_services_data(t):
    """[user] A framebuffer in boot services data, here half a page into its
    pages, which the memory map hands the OS once boot services exit, is
    passed on as framebuffer memory with the free memory around it cut back
    to whole pages, instead of stopping the boot."""
    r = boot_fake_gop_only(t, FAKEGOP_BS_DATA)
    t.expect_eq(r.int('framebuffer.count'), 1, 'one framebuffer: the second GOP, over the same memory, left out')
    t.expect_eq(int(r['framebuffer.address'], 16) & 0xfff, 0x800, 'the fake framebuffer, half a page in')


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'linux', 'gop', 'hostile'])
def gop_without_display(t):
    """[intent] The GOPs of GPUs with no display attached, their current mode
    0x0 with no framebuffer, are left alone rather than set another mode, as
    there is nothing to draw on: the boot goes on without a framebuffer, for
    the Limine protocol and, on x86, Linux."""
    r = boot_fake_gop_only(t, FAKEGOP_NO_DISPLAY)
    t.expect_eq(r.flag('framebuffer.response'), False, 'no framebuffer response')
    if t.port.is_x86:
        from cases.linux import bzimage, hexint, x86_report
        config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage', cmdline='x')
        m = probe_then_limine(t, fakegop(FAKEGOP_NO_DISPLAY), config, {'/bzImage': bzimage(t)}, display=False)
        t.expect_eq(hexint(x86_report(t, m), 'si.isvga'), 0, 'Linux: no framebuffer in screen_info')
        m.stop()


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'linux', 'gop', 'hostile'])
def gop_without_modes(t):
    """[spec] A GOP with no modes, its MaxMode 0 (UEFI 2.11 12.9.2.1), is
    passed over without a QueryMode() call, which the firmware of some GPUs
    with no display attached answers with EFI_SUCCESS and its outputs
    unwritten: the boot goes on without a framebuffer, for the Limine
    protocol and, on x86, Linux."""
    r = boot_fake_gop_only(t, FAKEGOP_NO_MODES)
    t.check('fakegop.query_without_modes' not in r.raw, 'no QueryMode() call on a GOP with no modes')
    t.expect_eq(r.flag('framebuffer.response'), False, 'no framebuffer response')
    if t.port.is_x86:
        from cases.linux import bzimage, hexint, x86_report
        config = 'timeout: 0\n' + entry('Linux', protocol='linux', path='boot():/bzImage', cmdline='x')
        m = probe_then_limine(t, fakegop(FAKEGOP_NO_MODES), config, {'/bzImage': bzimage(t)}, display=False)
        report = x86_report(t, m)
        t.check('fakegop.query_without_modes' not in report.raw, 'Linux: no QueryMode() call on a GOP with no modes')
        t.expect_eq(hexint(report, 'si.isvga'), 0, 'Linux: no framebuffer in screen_info')
        m.stop()


@check(ports=UEFI_PORTS, tags=['limine-protocol', 'gop', 'hostile'])
def gop_mode_information_unwritten(t):
    """[intent] A mode QueryMode() answers with EFI_SUCCESS and its outputs
    unwritten, which Limine tells by setting them to NULL first, is passed
    over: the EDID's for the current mode, and, where it is the current mode,
    the whole GOP."""
    def outputs_set_to_null(r, what):
        seen = re.findall(r'K fakegop\.unwritten=([0-9a-f]+)', r.raw)
        t.check(len(seen) > 0 and all(v == '0' for v in seen), f'{what}: the outputs set to NULL first: {seen}')

    r = boot_fake_gop_only(t, FAKEGOP_MODE1_UNWRITTEN)
    outputs_set_to_null(r, 'the EDID mode')
    t.expect_eq(r.int('framebuffer.count'), 1, 'one framebuffer: the second GOP, over the same memory, left out')
    t.expect_eq(r['framebuffer.0'], '640x480x16 pitch=1280 model=1 r=5:11 g=6:5 b=5:0', 'the current mode')
    r = boot_fake_gop_only(t, FAKEGOP_MODE1_UNWRITTEN | FAKEGOP_MODE1_CURRENT)
    outputs_set_to_null(r, 'the current mode')
    t.expect_eq(r.flag('framebuffer.response'), False, 'no framebuffer response')


@check(ports=['uefi-x86-64'], tags=['uefi', 'gop', 'gterm', 'multiboot1'])
def gop_framebuffer_unmapped(t):
    """A framebuffer that the firmware does not map shows Limine's menu, and
    what it panics with once boot services are gone, here at a memory map with
    more entries than Multiboot 1 takes."""
    from cases.fb_quirks import wait_fake_text
    from cases.multiboot import mb1_kernel
    config = 'timeout: no\n' + entry('Test', protocol='multiboot1', path='boot():/kernel', cmdline='x')
    m = probe_then_limine(t, 'fakegop:2 unmapgop fragment:180', config, {'/kernel': HostFile(mb1_kernel(t, 'video'))},
                          display=False)
    wait_fake_text(t, m, 'ARROWS', 800, 600, 3200)
    m.press('ret')
    wait_fake_text(t, m, 'Too many memory map entries', 800, 600, 3200)
    t.require('K unmapgop=0' in m.stream('debugcon').text(), 'the firmware does not map the framebuffer')
