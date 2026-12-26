import hashlib

from harness.api import check
from harness.media import HostFile, Tree
from harness.report import fnv1a, unescape
from harness.ports import UEFI_PORTS, quoted
from harness import authenticode, efivars, secureboot
from cases._common import entry, kernel_file, read, screen_text, wait_panic
from cases.chainload import EFI_ARCH, check_chainload_return, probe, probe_report
from cases.secureboot import b2, limine_efi
from cases.tpm import (ESCAPES, EV_IPL, LOG_FULL_WARNING, UNMEASURED_PROMPT, by_pcr, cc_extends,
                       events, sha256, tcg2_extends, tpm_firmware)


TAGS = ['authenticated-boot', 'secureboot', 'tpm']


def signed_probe(t):
    return HostFile(secureboot.sign(t.env, probe(t).path, t.path('signed-probe.efi')))


def authenticated_boot(t, config, files=None, *, keys=True, tpm=True, commands=None,
                       size_mb=64, revoked=None, secure_boot=True, enrolled=False,
                       limine_image=None, part_guid=None, app_dir='limine', smbios=None):
    code, template = tpm_firmware(t, tpm)
    image = limine_image or limine_efi(t, config if enrolled else None)
    tree = Tree()
    if commands is None:
        tree.add('/EFI/BOOT/' + t.port.efi_name, HostFile(image))
        tree.add('/boot/limine.conf', config)
    else:
        tree.add('/EFI/BOOT/' + t.port.efi_name, signed_probe(t))
        tree.add('/efiprobe.cmd', f'{commands} chain:\\EFI\\{app_dir}\\{t.port.efi_name}\n')
        tree.add(f'/EFI/{app_dir}/{t.port.efi_name}', HostFile(image))
        tree.add(f'/EFI/{app_dir}/limine.conf', config)
    for path, data in (files or {}).items():
        tree.add(path, data)
    variables = secureboot.enrolled_vars(t.env, t.port, t.path('sbvars.fd')) if keys else template
    if not secure_boot:
        variables = efivars.write(variables, t.path('sb-disabled.fd'), {
            secureboot.SECURE_BOOT_ENABLE: (secureboot.NV_BS, efivars.NO_TIME, b'\0')})
    if revoked is not None:
        dbx = secureboot.signature_list(secureboot.CERT_SHA256, secureboot.DBX_OWNER, revoked)
        variables = efivars.write(variables, t.path('dbxvars.fd'), {
            ('dbx', secureboot.IMAGE_SECURITY): (secureboot.AUTHENTICATED, secureboot.DBX_TIME, dbx)})
    disk = t.boot_disk(tree, size_mb=size_mb, part_guid=part_guid)
    return t.boot(disk, code_file=code, vars_file=variables,
                  tpm=t.software_tpm() if tpm else None, smbios=smbios,
                  **secureboot.machine_options(t.port))


def efi_config(cmdline='name:authenticated info'):
    return 'timeout: 0\nserial: yes\n' + entry('EFI', protocol='efi', path='boot():/kernel.efi',
                                              cmdline=cmdline)


def linux_config(cmdline='name:authenticated info', modules=(), extra=''):
    return 'timeout: 0\nserial: yes\n' + entry('Linux', protocol='linux', path='boot():/kernel.efi',
                                              cmdline=cmdline, modules=modules, extra=extra)


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_unmatched_boot_device(t):
    m = authenticated_boot(t, linux_config(), tpm=False, commands='orphan')
    message, screen = wait_panic(t, m)
    t.expect_eq(message, 'uefi: Cannot match boot device handle in authenticated boot', 'no disk fallback')
    t.check('Press any key' not in screen_text(screen), 'does not ask to scan unrelated disks')


@check(ports=UEFI_PORTS, tags=TAGS, timeout=300)
def authenticated_secure_boot_variables(t):
    config = 'timeout: no\neditor_enabled: yes\n' + entry('Linux', protocol='linux', path='boot():/missing')
    # Setup Mode, an absent SecureBoot, or SecureBoot=0 suffices to rule out
    # enforcement. AuditMode and DeployedMode do not override these readings.
    # With neither access attribute, only a clear SecureBoot is conclusive (39, 40).
    disabled = {0, 1, 2, 4, 6, 8, 9, 10, 11, 14, 17, 19, 20, 21, 29, 30, 31, 32, 34, 35, 37, 38, 39}
    enabled = {12, 15, 18, 23, 24, 25, 26, 27, 28, 33}
    for scenario in range(41):
        m = authenticated_boot(t, config, tpm=False, commands=f'fakesb:{scenario:x}')
        if scenario in disabled or scenario in enabled:
            text = screen_text(t.wait_text(m, 'ARROWS'))
            t.expect_eq('E Edit' in text, scenario in disabled,
                        f'editor follows runtime Secure Boot scenario {scenario}')
        else:
            message, _ = wait_panic(t, m)
            t.expect_eq(message, 'uefi: Cannot determine the firmware Secure Boot state',
                        f'indeterminate firmware variables scenario {scenario}')
        m.stop()


@check(ports=['uefi-x86-64'], tags=TAGS)
def authenticated_secure_boot_handoff(t):
    from cases.linux import bzimage, hexint, x86_report
    image = read(bzimage(t).path)
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path=f'boot():/Image#{b2(image)}', cmdline='x')
    for scenario, mode in (
        (1, 2),   # No SecureBoot, SetupMode=0.
        (9, 2),   # SecureBoot=1, SetupMode=1.
        (19, 2),  # SecureBoot=0 without boot service access.
        (20, 2),  # SecureBoot=0 without runtime access.
        (39, 2),  # SecureBoot=0 without either access attribute.
        (37, 2),  # SecureBoot unreadable, SetupMode=1.
        (18, 3),  # SecureBoot=1, no SetupMode.
    ):
        m = authenticated_boot(t, config, {'/Image': image}, tpm=False, enrolled=mode == 3,
                               commands=f'fakesb:{scenario:x}')
        t.expect_eq(hexint(x86_report(t, m), 'bp.secure_boot'), mode, f'Linux handoff: {scenario}')
        m.stop()

    m = authenticated_boot(t, config, {'/Image': image}, tpm=False, commands='fakesb:12')
    message, _ = wait_panic(t, m)
    t.check(message.startswith('efi: LoadImage failure'), 'missing SetupMode still requires verification')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_setup_mode_legacy(t):
    """Setup Mode retains the native loader and interactive editor."""
    config = 'timeout: no\neditor_enabled: yes\n' + entry('Linux', protocol='linux', path='boot():/missing')
    m = authenticated_boot(t, config, keys=False)
    text = screen_text(t.wait_text(m, 'ARROWS'))
    t.check('E Edit' in text, 'Setup Mode leaves the editor available')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_efi_entry_ignores_global_dtb(t):
    """global_dtb and dtb_path do not block generic protocol: efi entries under Secure Boot."""
    config = ('timeout: 0\nglobal_dtb: boot():/missing-global.dtb\n'
              + entry('EFI', protocol='efi', path='boot():/kernel.efi',
                      cmdline='name:efidtb info', extra='dtb_path: boot():/missing-entry.dtb'))
    m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)}, tpm=False)
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'efidtb', 'protocol: efi ignores global_dtb and dtb_path')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_secure_boot_disabled(t):
    config = 'timeout: 0\n' + entry('Native', path='boot():/native.elf', cmdline='native')
    m = authenticated_boot(t, config, {'/native.elf': HostFile(kernel_file(t, 'full'))},
                           secure_boot=False, tpm=False)
    t.expect_eq(unescape(t.kernel_report(m)['cmdline']), 'native',
                'native Limine protocol boots with Secure Boot disabled')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_menu_restrictions(t):
    config = ('timeout: no\neditor_enabled: yes\nglobal_dtb: boot():/missing.dtb\n'
              + entry('Linux', protocol='linux', path='boot():/missing'))
    m = authenticated_boot(t, config)
    text = screen_text(t.wait_text(m, 'ARROWS'))
    t.check('E Edit' not in text, 'configuration cannot enable the editor')
    t.check('UEFI Shell' not in text, 'shell shortcut is unavailable')
    m.press('e')
    t.check('protocol: linux' not in screen_text(t.wait_text(m, 'ARROWS')), 'editor shortcut does nothing')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_enrolled_config(t):
    config = 'timeout: 0\n' + entry('EFI', protocol='efi', path='boot():/kernel.efi',
                                    cmdline='name:enrolled info')
    m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)}, enrolled=True, tpm=False)
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'enrolled', 'enrolled config verified and booted cleanly')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_optional_resource_unauthenticated_config(t):
    from harness import images
    from harness.screen import Font, builtin_font
    bg = images.bmp(8, 8, [0xff0000] * 64)
    font = bytes(b ^ 0xff for b in builtin_font())
    config = (f'timeout: no\nwallpaper: boot():/bg.bmp#{b2(bg)}\n'
              f'term_font: boot():/font.bin#{b2(font)}\n'
              + entry('Linux', protocol='linux', path='boot():/missing'))
    m = authenticated_boot(t, config, {'/bg.bmp': bg, '/font.bin': font},
                           enrolled=False, tpm=False)
    scr = t.wait_text(m, 'ARROWS', font=Font())
    t.check('PANIC' not in screen_text(scr), 'menu shown in built-in font')
    t.check(m.screendump().count_colour(0xff0000) == 0, 'hashed wallpaper skipped without enrolled config')


def check_image_path(t, evs, binary, guid, path):
    import struct
    import uuid
    image = read(binary)
    digest, _ = authenticode.image_digest(image + bytes(-len(image) % 8))
    matches = [(i, data.encode('latin-1')) for i, (p, kind, h, data) in enumerate(evs)
               if (p, kind, h) == (4, 0x80000003, digest.hex())]
    t.require(len(matches) == 1, f'one firmware application event for {path}')
    index, event = matches[0]
    # EFI_IMAGE_LOAD_EVENT has a physical address followed by three UINTNs.
    header = struct.Struct('<QIII' if t.port.name == 'uefi-ia32' else '<QQQQ')
    t.require(len(event) >= header.size, 'complete image event header')
    nodes = event[header.size:]
    t.expect_eq(header.unpack_from(event)[-1], len(nodes), 'device path length')
    filename = ''
    partition = None
    while nodes != b'\x7f\xff\x04\x00':
        t.require(len(nodes) >= 4, 'complete device path node')
        kind, sub, size = struct.unpack_from('<BBH', nodes)
        t.require(4 <= size <= len(nodes), 'device path node size')
        node, nodes = nodes[:size], nodes[size:]
        if (kind, sub) == (4, 1):
            t.require(size == 42 and node[40:] == b'\x02\x02', 'GPT hard drive node')
            partition = str(uuid.UUID(bytes_le=node[24:40]))
        elif (kind, sub) == (4, 4):
            t.require(size >= 6 and node.endswith(b'\0\0'), 'terminated file path node')
            part = node[4:-2].decode('utf-16-le')
            if filename:
                filename = filename.rstrip('\\') + '\\'
                part = part.lstrip('\\')
            filename += part
    t.expect_eq(partition, guid, 'partition of ' + path)
    t.expect_eq(filename, path, 'full EFI file path')
    return index


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_swtpm_replay(t):
    command = 'name:replay readtpm'
    config = 'measured_boot: no\n' + efi_config(command)
    guid = 'a0b7bc3a-6df3-44c8-8334-6c8efa83b490'
    m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)}, tpm=True, part_guid=guid)
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'replay', 'signed child ran')
    t.expect_eq(report.int('tpm.truncated'), 0, 'complete firmware log')
    evs = events(report)
    for pcr in (4, 5, 7, 8, 9):
        value = bytes(32)
        for kind, digest, _ in by_pcr(evs, pcr):
            if kind != 3:  # EV_NO_ACTION is not extended.
                t.require(len(digest) == 64, f'PCR {pcr} event has a SHA-256 digest')
                value = hashlib.sha256(value + bytes.fromhex(digest)).digest()
        t.expect_eq(value.hex(), report[f'tpm.pcr.{pcr}'], f'PCR {pcr} replay against TPM2_PCR_Read')
    loader = check_image_path(t, evs, t.env.bin(t.port.efi_name), guid, '\\EFI\\BOOT\\' + t.port.efi_name)
    child = check_image_path(t, evs, probe(t).path, guid, r'\kernel.efi')
    cfg = (EV_IPL, sha256(config.encode()), 'limine_cfg')
    if t.expect_eq(by_pcr(evs, 9), [cfg], 'exact raw configuration'):
        t.check(loader < evs.index((9, *cfg)) < child, 'loader, configuration, then child')
    for kind, digest, _ in by_pcr(evs, 5):
        t.check(kind not in (EV_IPL, 6) and digest != cfg[1], 'no loader configuration or options in PCR 5')
    t.check(any(kind == 0x800000e0 for kind, _, _ in by_pcr(evs, 7)), 'firmware measured a signing authority')
    t.expect_eq(by_pcr(evs, 12), [], 'no PCR 12 event for EFI options')
    t.expect_eq(by_pcr(evs, 8), [], 'EFI options left to the child')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_efi_entry(t):
    config = 'timeout: 0\n' + entry('EFI', protocol='efi', path='boot():/kernel.efi', cmdline='name:efi info')
    m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)})
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'efi', 'generic signed EFI entry started')
    t.expect_eq(report['options'], 'name:efi info', 'EFI entry receives its command line')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_without_tpm(t):
    m = authenticated_boot(t, efi_config('name:notpm info'),
                           {'/kernel.efi': signed_probe(t)}, tpm=False)
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'notpm', 'signed EFI image runs without a TPM')
    t.check('Secure Boot is active without TPM 2.0 measurements.' in
            ESCAPES.sub('', m.stream('serial').text()), 'unmeasured state is reported')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_edit_config_without_resigning(t):
    limine = limine_efi(t)
    child = signed_probe(t)
    for name in ('first', 'second'):
        config = ('timeout: 0\nserial: yes\n' + entry('EFI', protocol='efi',
                  path=f'boot():/{name}.efi', cmdline=f'name:{name} info root=UUID={name} rw'))
        m = authenticated_boot(t, config, {f'/{name}.efi': child}, limine_image=limine)
        report = probe_report(t, m, timeout=120)
        t.expect_eq(report['name'], name, 'changed image selection started')
        t.expect_eq(report['options'], f'name:{name} info root=UUID={name} rw', 'changed options delivered')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_empty_load_options(t):
    for cmdline in (None, ''):
        config = efi_config(cmdline)
        files = {'/kernel.efi': signed_probe(t), '/efiprobe.cmd': 'name:empty info\n'}
        m = authenticated_boot(t, config, files, tpm=False)
        report = probe_report(t, m, timeout=120)
        t.expect_eq(report.int('options_is_null'), 1, 'NULL pointer')
        t.expect_eq(report.int('options_size'), 0, 'zero bytes')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_redundant_path_separators(t):
    config = 'timeout: 0\n' + entry('EFI', protocol='efi', path=r'boot()://\EFI//\kernel.efi//',
                                    cmdline='name:paths info')
    m = authenticated_boot(t, config, {'/EFI/kernel.efi': signed_probe(t)}, tpm=False)
    report = probe_report(t, m, timeout=120)
    t.expect_eq(unescape(report['file_path']), r'\EFI\kernel.efi', 'canonical loaded image path')
    device = unescape(report['device_path'])
    t.expect_eq(unescape(report['loaded_image_device_path']), device + r'/\EFI\kernel.efi',
                'LoadImage receives the partition and canonical file path')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_unsigned_linux(t):
    for payload in (probe(t), b'not a PE image'):
        m = authenticated_boot(t, linux_config(), {'/kernel.efi': payload})
        message, _ = wait_panic(t, m)
        t.check('LoadImage' in message, f'firmware refused unauthenticated image: {message}')
        t.check('K name=authenticated' not in m.stream(t.kernel_channel).text(), 'child was not entered')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_tampered_signature(t):
    image = bytearray(read(signed_probe(t).path))
    image[0x40] ^= 1
    m = authenticated_boot(t, linux_config(), {'/kernel.efi': bytes(image)})
    message, _ = wait_panic(t, m)
    t.check('LoadImage' in message, f'tampered signed image refused: {message}')
    t.check('K name=authenticated' not in m.stream(t.kernel_channel).text(),
            'tampered child was not entered')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_revoked_linux(t):
    """A valid db signature does not override an image hash revoked by dbx."""
    image = read(probe(t).path)
    image += b'\0' * (-len(image) % 8)
    digest, _ = authenticode.image_digest(image)
    m = authenticated_boot(t, linux_config(), {'/kernel.efi': signed_probe(t)}, revoked=digest)
    message, _ = wait_panic(t, m)
    t.check('LoadImage' in message, f'dbx-revoked signed image refused: {message}')
    t.check('K name=authenticated' not in m.stream(t.kernel_channel).text(), 'revoked child was not entered')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_wrong_signer(t):
    """PK authorises database updates, not EFI images in place of db."""
    key, certificate = secureboot.keys(t.env)['PK']
    image = authenticode.sign(probe(t).path, t.path('wrong-signer.efi'), key, certificate)
    m = authenticated_boot(t, linux_config(), {'/kernel.efi': HostFile(image)})
    message, _ = wait_panic(t, m)
    t.check('LoadImage' in message, f'image signed by a key absent from db refused: {message}')
    t.check('K name=authenticated' not in m.stream(t.kernel_channel).text(), 'untrusted child was not entered')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_efi_return(t):
    config = efi_config('name:inner exit:1234@returned_by_inner')
    for enrolled in (False, True):
        m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)}, tpm=False,
                               commands='name:outer', enrolled=enrolled)
        check_chainload_return(t, m)
        m.stop()


@check(ports=[p for p in UEFI_PORTS if p != 'uefi-loongarch64'], tags=TAGS)
def authenticated_loaded_image_device_and_path(t):
    for mode in (1, 2):
        config = efi_config('name:fakeimage info exit:1234@returned_by_inner')
        m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)},
                               tpm=False, commands=f'fakeimage:{mode:x}')
        check_chainload_return(t, m)
        text = m.stream(t.kernel_channel).text()
        if mode == 2:
            t.check('K fakeimage.fixture=1' in text, 'alternate filesystem device installed')
        t.check(f'K fakeimage.inject={mode} 1' in text, 'firmware file path fixture installed')
        t.check('K fakeimage.device=1' in text, 'device is restored only when NULL')
        t.check('K fakeimage.path=1' in text, 'firmware file path preserved')
        t.check(text.count('K fakeimage.full_free=') == 1, 'full path released exactly once after return')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_rejects_native_protocols(t):
    for protocol in ('limine', 'multiboot', 'multiboot1', 'multiboot2'):
        config = 'timeout: 0\n' + entry('Forbidden', protocol=protocol, path='boot():/missing')
        m = authenticated_boot(t, config, enrolled=False)
        message, _ = wait_panic(t, m)
        t.expect_eq(message, 'boot: Protocol is unavailable with firmware Secure Boot', protocol)
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_enrolled_protocol_whitelist(t):
    # BIOS entries are hidden by the UEFI menu before protocol dispatch.
    config = ('timeout: no\n' + entry('BIOS only', protocol='bios')
              + entry('Visible', protocol='unknown'))
    m = authenticated_boot(t, config, enrolled=True, tpm=False)
    text = screen_text(t.wait_text(m, 'Visible'))
    t.check('BIOS only' not in text, 'BIOS entry unavailable on UEFI')
    m.stop()

    forbidden = ['unknown', 'uefi', 'efi_chainload']
    if not t.port.is_x86:
        forbidden.extend(['multiboot', 'multiboot1', 'multiboot2'])
    for protocol in forbidden:
        config = 'timeout: 0\n' + entry('Forbidden', protocol=protocol, path='boot():/missing')
        m = authenticated_boot(t, config, enrolled=True, tpm=False)
        message, _ = wait_panic(t, m)
        t.expect_eq(message, 'boot: Protocol is unavailable with firmware Secure Boot', protocol)
        m.stop()


@check(ports=['uefi-ia32', 'uefi-x86-64'], tags=TAGS)
def authenticated_enrolled_multiboot(t):
    from cases.multiboot import mb1_kernel, mb1_report, mb2_kernel, mb2_report
    data = b'multiboot module'
    for protocol, kernel_file_, report_fn in (('multiboot', mb1_kernel, mb1_report),
                                              ('multiboot1', mb1_kernel, mb1_report),
                                              ('multiboot2', mb2_kernel, mb2_report)):
        kernel = read(kernel_file_(t))
        config = 'timeout: 0\n' + entry('Native', protocol=protocol, path=f'boot():/kernel#{b2(kernel)}',
                                        modules=[(f'boot():/mod#{b2(data)}', None)])
        m = authenticated_boot(t, config, {'/kernel': kernel, '/mod': data}, enrolled=True, tpm=False)
        report = report_fn(t, m)
        t.expect_eq(int(report['mod'].split()[-1], 16), int(fnv1a(data), 16), f'{protocol} module handed off')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_efi_options(t):
    command = 'name:efiopts info efi=nochunk,debug'
    m = authenticated_boot(t, efi_config(command), {'/kernel.efi': signed_probe(t)})
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['options'], command, 'ordinary EFI stub options pass through')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_measurement_capabilities(t):
    config = 'measured_boot: no\nquiet: yes\n' + efi_config('name:limited info')
    child = signed_probe(t)
    for flags, reason in (
        (0x10, 'No active SHA-2 bank reported'),
        (0x20, 'No TCG 2.0 event log'),
        (0x400, 'Missing active PCR bank information'),
        (0x800, 'Old TCG2 version'),
        (0x1000, 'No active SHA-2 bank reported'),
        (0x2000, 'Old TCG2 version'),
        (0x4000, 'No active SHA-2 bank reported'),
        (0x8020, 'No TCG 2.0 event log'),
    ):
        m = authenticated_boot(t, config, {'/kernel.efi': child}, tpm=False,
                               commands=f'faketcg2:{flags:x}')
        m.wait_for(t.kernel_channel, 'K name=limited', 120)
        serial = ESCAPES.sub('', m.stream('serial').text())
        t.expect_eq(serial.count(f'WARNING: tpm: {reason}. Continuing measurements.'), 1, f'{flags:x}')
        t.check(UNMEASURED_PROMPT not in serial, 'no prompt')
        evs = tcg2_extends(m.stream(t.kernel_channel).text())
        t.expect_eq([(p, h, n) for p, k, h, n, _ in evs if k == EV_IPL],
                    [(9, int(fnv1a(config.encode()), 16), len(config))], f'extended despite {flags:x}')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_measurement_hardware_absent(t):
    m = authenticated_boot(t, efi_config('name:absent info'), {'/kernel.efi': signed_probe(t)},
                           tpm=False, commands='faketcg2:80')
    m.wait_for(t.kernel_channel, 'K name=absent', 120)
    serial = ESCAPES.sub('', m.stream('serial').text())
    t.expect_eq(serial.count('Secure Boot is active without TPM 2.0 measurements.'), 1, 'faketcg2:80')
    text = m.stream(t.kernel_channel).text()
    t.check(not any(k == EV_IPL for _, k, *_ in tcg2_extends(text)), 'no loader extend')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_measurement_errors(t):
    for flags, expected in (
        (0x40, 'tpm: Failed to query TPM 2.0 capabilities'),
        (0x100, 'tpm: Failed to query TPM 2.0 capabilities'),
        (2, 'tpm: authenticated boot measurement failed'),
        (0x12, 'tpm: authenticated boot measurement failed'),
    ):
        m = authenticated_boot(t, efi_config(), tpm=False, commands=f'faketcg2:{flags:x}')
        message, screen = wait_panic(t, m)
        t.check(message.startswith(expected), f'faketcg2:{flags:x}: {message}')
        t.check(UNMEASURED_PROMPT not in screen_text(screen), 'no prompt to continue')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_cc_capabilities(t):
    config = 'measured_boot: no\nquiet: yes\n' + efi_config('name:cc info')
    child = signed_probe(t)
    for flags, reason in ((0, None), (0x10, 'No SHA-2 measurement registers reported'),
                          (0x20, 'No TCG 2.0 event log'),
                          (0x800, 'Old CC measurement protocol version')):
        m = authenticated_boot(t, config, {'/kernel.efi': child}, tpm=False,
                               commands=f'fakecc:{flags:x}')
        m.wait_for(t.kernel_channel, 'K name=cc', 120)
        serial = ESCAPES.sub('', m.stream('serial').text())
        t.expect_eq(serial.count('WARNING: tpm:'), 1 if reason else 0, f'fakecc:{flags:x}')
        if reason:
            t.check(f'WARNING: tpm: {reason}. Continuing measurements.' in serial, reason)
        t.check(UNMEASURED_PROMPT not in serial, 'no prompt')
        evs = cc_extends(m.stream(t.kernel_channel).text())
        t.expect_eq([(p, mr, h, n) for p, mr, k, h, n, _ in evs if k == EV_IPL],
                    [(9, 3, int(fnv1a(config.encode()), 16), len(config))], f'extended despite {flags:x}')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_cc_errors(t):
    for flags, expected in ((0x100, 'tpm: Failed to query CC measurement capabilities'),
                            (1, 'tpm: authenticated boot measurement failed'),
                            (2, 'tpm: authenticated boot measurement failed')):
        m = authenticated_boot(t, efi_config(), tpm=False, commands=f'fakecc:{flags:x}')
        message, screen = wait_panic(t, m)
        t.check(message.startswith(expected), f'fakecc:{flags:x}: {message}')
        t.check(UNMEASURED_PROMPT not in screen_text(screen), 'no prompt to continue')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_tpm_strong_banks(t):
    config = 'measured_boot: no\n' + efi_config('name:banks info')
    child = signed_probe(t)
    for flags in (0, 0x200):
        m = authenticated_boot(t, config, {'/kernel.efi': child}, tpm=False,
                               commands=f'faketcg2:{flags:x}')
        m.wait_for(t.kernel_channel, 'K name=banks', 120)
        serial = ESCAPES.sub('', m.stream('serial').text())
        t.check('WARNING: tpm:' not in serial, f'no warning for active bank: {flags:x}')
        evs = tcg2_extends(m.stream(t.kernel_channel).text())
        t.expect_eq([(p, h, n) for p, k, h, n, _ in evs if k == EV_IPL],
                    [(9, int(fnv1a(config.encode()), 16), len(config))], f'TPM active banks: {flags:x}')
        m.stop()


@check(ports=['uefi-x86-64'], tags=TAGS)
def authenticated_tpm_log_selection(t):
    from cases.linux import bzimage, x86_report
    image = read(bzimage(t).path)
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path=f'boot():/Image#{b2(image)}', cmdline='x')
    for flags, formats in ((0x8000, ['2']), (0x8020, ['1']), (0x20, []), (0x8004, ['2', '1']), (0x400, ['2'])):
        m = authenticated_boot(t, config, {'/Image': image}, tpm=False, enrolled=True,
                               commands=f'faketcg2:{flags:x}')
        report = x86_report(t, m)
        text = m.stream(t.kernel_channel).text()
        calls = [line.split('=')[-1] for line in text.splitlines() if line.startswith('K tcg2.event_log=')]
        t.expect_eq(calls, formats, f'log selection: {flags:x}')
        t.check('tpm_log.size' not in report, 'no table without usable log data')
        t.expect_eq([p for p, k, *_ in tcg2_extends(text) if k == EV_IPL], [9, 8, 8, 9],
                    'configuration, command line, path, and kernel measured')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_tpm_volume_full(t):
    child = signed_probe(t)
    m = authenticated_boot(t, efi_config('name:volfull info'), {'/kernel.efi': child},
                           tpm=False, commands='faketcg2:8')
    m.wait_for(t.kernel_channel, 'K name=volfull', 120)
    serial = ESCAPES.sub('', m.stream('serial').text())
    t.expect_eq(serial.count(LOG_FULL_WARNING), 1, 'warned exactly once')
    t.check(UNMEASURED_PROMPT not in serial, 'no prompt')
    text = m.stream(t.kernel_channel).text()
    pcrs = [p for p, k, *_ in tcg2_extends(text) if k == EV_IPL]
    t.expect_eq(pcrs, [9], 'one config extend, no retries')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_rejected_image_no_options(t):
    m = authenticated_boot(t, efi_config('name:unsigned info'), {'/kernel.efi': probe(t)},
                           tpm=False, commands='faketcg2:0')
    message, _ = wait_panic(t, m)
    t.check('LoadImage' in message, f'firmware refused the image: {message}')
    t.expect_eq([p for p, k, *_ in tcg2_extends(m.stream(t.kernel_channel).text()) if k == EV_IPL],
                [9], 'config measured, rejected child options never extended')


@check(ports=[p for p in UEFI_PORTS if p != 'uefi-loongarch64'], tags=TAGS)
def authenticated_firmware_errors(t):
    flag = 1 << (31 if t.port.name == 'uefi-ia32' else 63)
    for commands, expected in (
        ('fakeimage:3', f'efi: LoadImage failure (0x{flag | 26:x}); UnloadImage failure (0x{flag | 15:x})'),
        ('fakeimage:4', f'efi: HandleProtocol failure (0x{flag | 7:x}); UnloadImage failure (0x{flag | 15:x})'),
        ('faketcg2:0 fakeimage:5', f'tpm: Failed to free event buffer (0x{flag | 2:x})'),
    ):
        m = authenticated_boot(t, efi_config(), {'/kernel.efi': signed_probe(t)},
                               tpm=False, commands=commands)
        message, _ = wait_panic(t, m)
        t.expect_eq(message, expected, 'firmware failure remains visible')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_uri_dispatch(t):
    for image, expected in (
        ('tftp(not-an-ip):/child', 'tftp: Invalid ipv4 address: not-an-ip'),
        ('boot():/kernel.efi#abc', 'Hash must be 64 BLAKE3, 128 BLAKE2b, or 256 BLAKE3 characters long'),
    ):
        config = 'timeout: 0\n' + entry('Linux', protocol='linux', path=image)
        m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)}, tpm=False)
        message, screen = wait_panic(t, m)
        t.expect_eq(message, expected, image)
        t.check('Press a key' not in screen_text(screen), 'URI error cannot return to the menu')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_rejects_directories(t):
    config = 'timeout: 0\n' + entry('EFI', protocol='efi', path='boot():/EFI')
    m = authenticated_boot(t, config, tpm=False)
    message, _ = wait_panic(t, m)
    t.expect_eq(message, 'efi: Failed to open image with path `boot():/EFI`. Is the path correct?',
                'directory refused as image')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_custom_config_directory(t):
    config = 'measured_boot: yes\n' + efi_config('name:custom readtpm')
    files = {'/kernel.efi': signed_probe(t), '/boot/limine.conf': efi_config('name:fallback')}
    m = authenticated_boot(t, config, files, commands='info', app_dir='custom#dir')
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'custom', 'configuration beside the EFI image takes precedence')
    t.expect_eq(by_pcr(events(report), 9), [(EV_IPL, sha256(config.encode()), 'limine_cfg')],
                'raw configuration beside the EFI image')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_config_source_partition(t):
    from harness.media import Fat, Part
    code, _ = tpm_firmware(t)
    boot = Tree({'/EFI/BOOT/' + t.port.efi_name: HostFile(limine_efi(t))})
    config = 'timeout: 0\n' + entry('EFI', protocol='efi', path='boot():/child.efi',
                                    cmdline='name:cfgpart readtpm')
    files = {'/limine.conf': config, '/child.efi': signed_probe(t)}
    guid = 'd089af74-2f53-4d4d-bb7c-c032faabc94c'
    part = Part(size_mb=64, guid=guid, fs=Fat(files=files))
    esp = 'f1157892-b5bb-4a60-82bd-345007f61639'
    disk = t.boot_disk(boot, size_mb=144, part_guid=esp, extra_parts=[part])
    variables = secureboot.enrolled_vars(t.env, t.port, t.path('vars.fd'))
    m = t.boot(disk, code_file=code, vars_file=variables, tpm=t.software_tpm(),
               **secureboot.machine_options(t.port))
    report = probe_report(t, m, timeout=120)
    evs = events(report)
    check_image_path(t, evs, t.env.bin(t.port.efi_name), esp, '\\EFI\\BOOT\\' + t.port.efi_name)
    check_image_path(t, evs, probe(t).path, guid, r'\child.efi')
    t.expect_eq(by_pcr(evs, 9), [(EV_IPL, sha256(config.encode()), 'limine_cfg')],
                'raw configuration on the second partition')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_config_partition_search(t):
    from harness.media import Fat, Part
    code, _ = tpm_firmware(t, False)
    boot = Tree({'/EFI/BOOT/' + t.port.efi_name: HostFile(limine_efi(t))})
    variables = secureboot.enrolled_vars(t.env, t.port, t.path('vars.fd'))
    for image in ('boot():/child.efi', 'boot(2):/child.efi'):
        config = 'timeout: 0\n' + entry('EFI', protocol='efi', path=image, cmdline='name:otherpart info')
        files = {'/limine.conf': config, '/child.efi': signed_probe(t)}
        # Neither the boot ESP nor partition 2 supplies a configuration.
        parts = [Part(size_mb=4), Part(size_mb=64, fs=Fat(files=files))]
        disk = t.boot_disk(boot, size_mb=144, extra_parts=parts)
        m = t.boot(disk, code_file=code, vars_file=variables, **secureboot.machine_options(t.port))
        if image.startswith('boot()'):
            t.expect_eq(probe_report(t, m, timeout=120)['name'], 'otherpart', 'continued past non-filesystems')
        else:
            message, _ = wait_panic(t, m)
            t.expect_eq(message, f'efi: Failed to open image with path `{image}`. Is the path correct?',
                        'no fallback to a different partition for the image')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_guid_and_fslabel_paths(t):
    guid = '12345678-1234-4321-8765-abcdef012345'
    for volume in ('fslabel(LIMINE)', f'guid({guid})'):
        config = 'timeout: 0\n' + entry('Test', protocol='efi', path=volume + ':/kernel.efi',
                                       cmdline='name:nonboot info')
        m = authenticated_boot(t, config, {'/kernel.efi': signed_probe(t)}, tpm=False, part_guid=guid)
        report = probe_report(t, m, timeout=120)
        t.expect_eq(report['name'], 'nonboot', f'{volume} image booted')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_panic_halts_without_tpm(t):
    """Errors halt without returning to the menu under Secure Boot even without a TPM."""
    cases = [
        ('timeout: 0\n//Orphan\n    protocol: linux\n',
         'config: Malformed config file. Parentless child.'),
        ('timeout: 0\n/MissingProto\n    path: boot():/kernel.efi\n',
         'Boot protocol not specified for this entry'),
        ('timeout: 0\n' + entry('NoPath', protocol='efi'),
         'efi: Image path not specified'),
        ('timeout: 0\n' + entry('NoEntry', protocol='efi_boot_entry'),
         'efi_boot_entry: No entry specified'),
        ('timeout: 0\n' + entry('MissingEntry', protocol='efi_boot_entry',
                                extra='entry: NoSuchBootEntry'),
         "efi_boot_entry: Failed to find boot entry 'NoSuchBootEntry'"),
    ]
    for config, expected in cases:
        m = authenticated_boot(t, config, tpm=False)
        message, screen = wait_panic(t, m)
        text = screen_text(screen)
        t.expect_eq(message, expected, expected)
        t.check('System halted.' in text and 'Press a key' not in text,
                f'non-interactive halt for {expected}')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_efi_restrictions(t):
    child = signed_probe(t)
    for config, expected in (
        ('timeout: 0\n' + entry('EFI', protocol='efi', path='$boot():/kernel.efi'),
         'uri: Compressed URIs are unavailable in authenticated boot'),
        ('timeout: 0\n' + entry('EFI', protocol='efi'),
         'efi: Image path not specified'),
    ):
        m = authenticated_boot(t, config, {'/kernel.efi': child}, tpm=False)
        message, _ = wait_panic(t, m)
        t.expect_eq(message, expected, expected)
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_path_dot_normalisation(t):
    child = signed_probe(t)
    config = ('timeout: 0\n'
              + entry('EFI', protocol='efi', path='boot():/EFI/./sub/../kernel.efi',
                      cmdline='name:norm info'))
    m = authenticated_boot(t, config, {'/EFI/kernel.efi': child}, tpm=False)
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'norm', 'normalised path booted')
    t.expect_eq(unescape(report['file_path']), r'\EFI\kernel.efi', 'canonical file path')
    m.stop()

    for bad_path in ('boot():/../kernel.efi', 'boot():/EFI/../../kernel.efi'):
        config = 'timeout: 0\n' + entry('EFI', protocol='efi', path=bad_path)
        m = authenticated_boot(t, config, {'/kernel.efi': child}, tpm=False)
        message, _ = wait_panic(t, m)
        t.expect_eq(message,
                    f'efi: Failed to open image with path `{bad_path}`. Is the path correct?',
                    f'rejected escaping path {bad_path}')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_config_directory_rejected(t):
    code, _ = tpm_firmware(t, False)
    tree = Tree({
        '/EFI/BOOT/' + t.port.efi_name: HostFile(limine_efi(t)),
        '/EFI/BOOT/limine.conf/dummy': b'not a file',
    })
    variables = secureboot.enrolled_vars(t.env, t.port, t.path('vars.fd'))
    m = t.boot(t.boot_disk(tree), code_file=code, vars_file=variables,
               **secureboot.machine_options(t.port))
    message, screen = wait_panic(t, m)
    t.expect_eq(message, 'config: Configuration file not found in authenticated boot',
                'directory named limine.conf is rejected')
    t.check('Press a key' not in screen_text(screen), 'halts without empty menu')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_smbios_config(t):
    child = signed_probe(t)
    smbios_cfg = 'timeout:_0;/SMBIOS;protocol:_efi;path:_boot():/kernel.efi;cmdline:_name:smbios_info'
    m = authenticated_boot(t, 'timeout: no\n', {'/kernel.efi': child}, tpm=False,
                           commands=f'smbioscfg:{smbios_cfg}')
    report = probe_report(t, m, timeout=120)
    t.expect_eq(report['name'], 'smbios', 'SMBIOS Type 11 config boots signed EFI image')
    m.stop()

    smbios_file = t.path('smbios.txt')
    smbios_tpm_cfg = (
        'timeout: 0\n'
        + entry('SMBIOS TPM', protocol='efi', path='boot():/kernel.efi',
                cmdline='name:smbiostpm info readtpm')
    )
    with open(smbios_file, 'w') as f:
        f.write('limine:config:' + smbios_tpm_cfg)
    m = authenticated_boot(t, 'timeout: no\n', {'/kernel.efi': child}, tpm=True,
                           smbios=[f'type=11,path={quoted(smbios_file)}'])
    report_tpm = probe_report(t, m, timeout=120)
    t.expect_eq(report_tpm['name'], 'smbiostpm', 'SMBIOS Type 11 config measured and booted')
    evs = events(report_tpm)
    t.expect_eq(by_pcr(evs, 9), [(EV_IPL, sha256(smbios_tpm_cfg.encode()), 'limine_cfg')],
                'SMBIOS config digest matches PCR 9')
    m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_efi_boot_entry(t):
    import struct
    from harness.efivars import GLOBAL, load_option, utf16z
    code, _ = tpm_firmware(t, False)
    option = load_option('Probe Boot Entry', '\\probe.efi', utf16z('name:bootnext'))
    limine = load_option('Limine', '\\EFI\\BOOT\\' + t.port.efi_name)
    config = 'timeout: 0\n/Next\n    protocol: efi_boot_entry\n    entry: probe boot ENTRY\n'
    tree = Tree({
        '/EFI/BOOT/' + t.port.efi_name: HostFile(limine_efi(t)),
        '/boot/limine.conf': config,
        '/probe.efi': signed_probe(t),
    })
    enrolled = secureboot.enrolled_vars(t.env, t.port, t.path('vars-base.fd'))
    variables = efivars.store(enrolled, t.path('vars.fd'), [
        ('Boot0001', GLOBAL, limine),
        ('Boot0042', GLOBAL, option),
        ('BootOrder', GLOBAL, struct.pack('<HH', 0x1, 0x42)),
    ])
    m = t.boot(t.boot_disk(tree), code_file=code, vars_file=variables,
               no_reboot=False, **secureboot.machine_options(t.port))
    m.wait_for(t.kernel_channel, 'K name=bootnext', 120)
    m.qmp.cmd('query-status')
    t.check(any(e['event'] == 'RESET' for e in m.qmp.events),
            'signed BootNext target ran after reboot under Secure Boot')


@check(ports=[p for p in UEFI_PORTS if p != 'uefi-loongarch64'], tags=TAGS)
def authenticated_locate_protocol_errors(t):
    m = authenticated_boot(t, efi_config(), tpm=False, commands='locfail:1')
    message, _ = wait_panic(t, m)
    t.check(message.startswith('tpm: Failed to locate EFI_TCG2_PROTOCOL'), f'locfail:1: {message}')


def linux_image(t):
    from cases.linux import bzimage, stub
    return read((bzimage(t) if t.port.is_x86 else stub(t)).path)


def signed_linux(t, size=0, bss=0, nt_offset=None):
    """The native test kernel with a PE header in its first sector. Its EFI
    entry just returns success. Only a native boot produces a report."""
    from harness import pe
    raw = linux_image(t)
    code = raw[512:]
    entry_rva = pe.PAGE
    if t.port.is_x86:
        entry_rva += len(code)
        code += b'\x31\xc0\xc3'  # xor eax, eax; ret
    code = code.ljust(size, b'\0')
    flags = pe.SCN_CODE | pe.SCN_READ | pe.SCN_EXECUTE
    image = pe.build(pe.PE_MACHINES[EFI_ARCH[t.port.name]], 0, entry_rva,
                     [(b'.text', pe.PAGE, len(code) + bss, code, flags)], True,
                     nt_offset=pe.NT if nt_offset is None else nt_offset)
    header = bytearray(image.data[:512])
    if t.port.is_x86:
        header[0x1f1:] = raw[0x1f1:512]
    else:
        header[:0x3c] = raw[:0x3c]
    source = t.path('Image')
    with open(source, 'wb') as f:
        f.write(header)
        f.write(image.data[512:])
    return read(secureboot.sign(t.env, source, t.path('signed-Image')))


@check(ports=['uefi-ia32', 'uefi-x86-64'], tags=TAGS)
def authenticated_large_linux(t):
    """LoadImage needs contiguous memory below 4GiB for a large kernel."""
    from cases.linux import hexint, x86_report
    # Neither the firmware's usual free space nor the file size covers the image.
    image = signed_linux(t, size=40 << 20, bss=64 << 20)
    m = authenticated_boot(t, linux_config('large'), {'/kernel.efi': image}, tpm=False)
    report = x86_report(t, m)
    t.expect_eq(hexint(report, 'bp.secure_boot'), 3, 'native Secure Boot handoff')
    t.expect_eq(report['cmdline'], 'large', 'large signed kernel booted')


@check(ports=['uefi-ia32', 'uefi-x86-64'], tags=TAGS)
def authenticated_unaligned_large_linux(t):
    """pe_load_size() reads SizeOfImage even when e_lfanew is not 8-byte aligned."""
    from cases.linux import hexint, x86_report
    # Match kernels such as Linux 5.15 whose PE header starts at 0x82 with a
    # SizeOfImage far larger than the file itself.
    image = signed_linux(t, bss=70 << 20, nt_offset=0x82)
    m = authenticated_boot(t, linux_config('unaligned'), {'/kernel.efi': image}, tpm=False)
    report = x86_report(t, m)
    t.expect_eq(hexint(report, 'bp.secure_boot'), 3, 'native Secure Boot handoff')
    t.expect_eq(report['cmdline'], 'unaligned', 'unaligned large signed kernel booted')


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_linux_initrd(t):
    from cases.linux import hexint, initrd_image, stub_report, x86_report
    command = 'console=ttyS0 initrd=/other dtb=/another'
    modules = [('/first', b'first'), ('/second', b'second initramfs')]
    for enrolled in (False, True):
        image = linux_image(t) if enrolled else signed_linux(t)

        def uri(path, data):
            return 'boot():' + path + ('#' + b2(data) if enrolled else '')

        config = 'timeout: 0\nmeasured_boot: no\n' + entry(
            'Native', protocol='linux', path=uri('/vmlinuz', image), cmdline=command,
            modules=[(uri(path, data), None) for path, data in modules])
        files = {'/vmlinuz': image, **dict(modules)}
        m = authenticated_boot(t, config, files, tpm=False, enrolled=enrolled,
                               commands='faketcg2:0 fakeimage:6')
        report = x86_report(t, m) if t.port.is_x86 else stub_report(t, m)
        if t.port.arch != 'loongarch64':
            field = 'bp.secure_boot' if t.port.is_x86 else 'chosen.linux,uefi-secure-boot'
            t.expect_eq(hexint(report, field), 3, 'native Secure Boot handoff')
        args = 'cmdline' if t.port.is_x86 or t.port.arch == 'loongarch64' else 'chosen.bootargs'
        t.expect_eq(unescape(report[args]), command, 'native command line unchanged')
        name = 'ramdisk.hash' if t.port.is_x86 else 'initrd.hash'
        t.expect_eq(hexint(report, name), int(fnv1a(initrd_image(modules)), 16),
                    'both initramfs files delivered with padding')
        text = m.stream(t.kernel_channel).text()
        t.expect_eq(text.count('K fakeimage.load='), int(not enrolled), 'LoadImage only without enrollment')
        t.expect_eq(text.count('K fakeimage.unload='), int(not enrolled), 'verified image unloaded')
        t.check('K fakeimage.start=' not in text, 'no EFI entry into the kernel')
        if not enrolled:
            t.check('K fakeimage.load=' + fnv1a(image).lstrip('0') in text, 'firmware saw the kernel bytes')
        evs = tcg2_extends(text)
        t.expect_eq([desc for p, k, _, _, desc in evs if p == 9 and k == EV_IPL][:1],
                    ['limine_cfg'], 'configuration description with or without enrollment')
        expected = [(9, config.encode()), (8, command.encode()), (8, b'boot():/vmlinuz'), (9, image)]
        for path, data in modules:
            expected.extend([(8, ('boot():' + path).encode()), (9, data)])
        t.expect_eq([(p, h, n) for p, k, h, n, _ in evs if k == EV_IPL],
                    [(p, int(fnv1a(data), 16), len(data)) for p, data in expected],
                    'raw config, command line, paths, kernel, and unpadded initramfs contents')
        m.stop()


@check(ports=UEFI_PORTS, tags=TAGS)
def authenticated_linux_dtb(t):
    for config in ('global_dtb: boot():/external.dtb\n' + linux_config(),
                   linux_config(extra='dtb_path: boot():/external.dtb')):
        m = authenticated_boot(t, config, tpm=False)
        t.expect_eq(wait_panic(t, m)[0], 'linux: External device trees are unavailable in authenticated boot',
                    'no external device tree without an enrolled configuration')
        m.stop()


@check(ports=['uefi-x86-64'], tags=TAGS)
def authenticated_linux_firmware_errors(t):
    image = signed_linux(t)
    for mode, reason in ((3, 'LoadImage failure (0x800000000000001a); UnloadImage failure'),
                         (4, 'UnloadImage failure')):
        m = authenticated_boot(t, linux_config(), {'/kernel.efi': image}, tpm=False,
                               commands=f'fakeimage:{mode}')
        t.expect_eq(wait_panic(t, m)[0], f'efi: {reason} (0x800000000000000f)',
                    'native boot stops if firmware cannot release the verified image')
        m.stop()


def linux_files(t, enrolled):
    kernel = linux_image(t) if enrolled else signed_linux(t)
    data = b'network or CD initrd'
    image = 'boot():/vmlinuz'
    initrd = 'boot():/initrd'
    if enrolled:
        image += '#' + b2(kernel)
        initrd += '#' + b2(data)
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path=image, cmdline='native',
                                   modules=[(initrd, None)])
    loader = limine_efi(t, config if enrolled else None)
    return HostFile(loader), Tree({'/boot/limine.conf': config, '/vmlinuz': kernel, '/initrd': data}), data


def check_linux_files(t, m, data):
    from cases.linux import hexint, x86_report
    report = x86_report(t, m)
    t.expect_eq(hexint(report, 'bp.secure_boot'), 3, 'authenticated native kernel')
    t.expect_eq(hexint(report, 'ramdisk.hash'), int(fnv1a(data), 16), 'initramfs delivered')
    m.stop()


@check(ports=['uefi-x86-64'], tags=TAGS)
def authenticated_el_torito_iso(t):
    from harness.media import Fat, Iso
    from harness.ports import Drive
    code, _ = tpm_firmware(t, False)
    for enrolled in (False, True):
        loader, tree, data = linux_files(t, enrolled)
        esp = Tree({'/EFI/BOOT/' + t.port.efi_name: loader})
        if enrolled:
            esp.add('/EFI/BOOT/limine.conf', 'timeout: no\n')
        size = 8 * 1024 * 1024
        efiboot = t.path('efiboot.img')
        with open(efiboot, 'wb') as f:
            f.truncate(size)
        Fat(16, files=esp).write_into(efiboot, 0, size, t.workdir)
        tree.add('/boot/efiboot.img', HostFile(efiboot))
        iso = t.path('el-torito.iso')
        Iso(tree, uefi_boot='/boot/efiboot.img', hybrid=False).build(iso, t.workdir)
        variables = secureboot.enrolled_vars(t.env, t.port, t.path('isovars.fd'))
        m = t.machine(drives=[Drive(iso, media='cdrom', bootindex=0)],
                      code_file=code, vars_file=variables, **secureboot.machine_options(t.port))
        check_linux_files(t, m, data)


@check(ports=['uefi-x86-64'], tags=TAGS)
def authenticated_pxe(t):
    code, _ = tpm_firmware(t, False)
    for enrolled in (False, True):
        loader, tree, data = linux_files(t, enrolled)
        tree.add('/' + t.port.efi_name, loader)
        variables = secureboot.enrolled_vars(t.env, t.port, t.path('pxevars.fd'))
        m = t.boot_pxe(tree, t.port.efi_name, code_file=code, vars_file=variables,
                       **secureboot.machine_options(t.port))
        check_linux_files(t, m, data)
