import hashlib
import shutil
import subprocess

from harness.api import check
from harness.media import HostFile, Tree
from harness.ports import UEFI_PORTS
from harness.report import fnv1a, unescape
from harness import images, secureboot
from harness.screen import Font, builtin_font
from cases._common import entry, kernel_file, read, screen_text, wait_panic
from cases.linux import bzimage, hexint, initrd_image, stub, stub_report, x86_report

# [intent] marks what only Limine's code says.


def b2(data):
    return hashlib.blake2b(data).hexdigest()


def need_firmware(t):
    fw = secureboot.firmware(t.env, t.port)
    if fw is None:
        t.skip('no Secure Boot capable firmware image (ovmf-*-secboot.fd)')
    return fw


def limine_efi(t, config=None):
    """Limine signed with the db key, with config's hash enrolled first."""
    name = t.port.efi_name
    path = t.path(name)
    shutil.copyfile(t.env.bin(name), path)
    if config is not None:
        res = subprocess.run([t.env.bin('limine'), 'enroll-config', '--quiet', path, b2(config.encode())],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        t.require(res.returncode == 0, f'enroll-config: {res.stdout.decode()}')
    return secureboot.sign(t.env, path, t.path('signed-' + name))


def sb_boot(t, config, enrolled=True, files=None, keys=True, **machine):
    """Boot signed Limine with config, its hash enrolled unless not enrolled,
    on firmware with the checks' keys enrolled, or with none (Setup Mode)."""
    code, template = need_firmware(t)
    tree = Tree()
    tree.add('/EFI/BOOT/' + t.port.efi_name, HostFile(limine_efi(t, config if enrolled else None)))
    tree.add('/boot/limine.conf', config)
    kernel = open(kernel_file(t, 'full'), 'rb').read()
    tree.add('/boot/kernel.elf', kernel)
    for path, data in (files or {}).items():
        tree.add(path, data)
    vars_path = template
    if keys:
        vars_path = secureboot.enrolled_vars(t.env, t.port, t.path(f'sbvars{t.counter}.fd'))
        t.counter += 1
    return t.boot(t.boot_disk(tree), code_file=code, vars_file=vars_path,
                  **secureboot.machine_options(t.port), **machine)


def kernel_entry(t, hashed=True, extra='', modules=(), cmdline='secure boot'):
    kernel = open(kernel_file(t, 'full'), 'rb').read()
    path = 'boot():/boot/kernel.elf' + (f'#{b2(kernel)}' if hashed else '')
    return entry('Test', path=path, cmdline=cmdline, modules=modules, extra=extra)


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_enforced(t):
    """With Secure Boot active and the config hash enrolled, a config whose
    paths all carry hashes boots."""
    data = b'module contents'
    config = 'timeout: 0\n' + kernel_entry(t, modules=[(f'boot():/boot/m.bin#{b2(data)}', None)])
    m = sb_boot(t, config, files={'/boot/m.bin': data})
    report = t.kernel_report(m)
    t.expect_eq(unescape(report['cmdline']), 'secure boot', 'native kernel booted')
    t.expect_eq(report['module.00.hash'], fnv1a(data), 'verified module delivered')


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_path_needs_hash(t):
    """Every path must carry a hash."""
    m = sb_boot(t, 'timeout: 0\n' + kernel_entry(t, hashed=False))
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, 'Secure Boot is active and URI `boot():/boot/kernel.elf` has no associated hash!',
                '[intent] a kernel path without a hash')


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_config_mismatch(t):
    """The config is checked against the enrolled hash on every boot."""
    code, _ = need_firmware(t)
    config = 'timeout: 0\n' + kernel_entry(t)
    tree = Tree()
    tree.add('/EFI/BOOT/' + t.port.efi_name, HostFile(limine_efi(t, config)))
    tree.add('/boot/limine.conf', config.replace('secure boot', 'tampered'))
    tree.add('/boot/kernel.elf', HostFile(kernel_file(t, 'full')))
    vars_path = secureboot.enrolled_vars(t.env, t.port, t.path('sbvars.fd'))
    m = t.boot(t.boot_disk(tree), code_file=code, vars_file=vars_path, **secureboot.machine_options(t.port))
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, '!!! CHECKSUM MISMATCH FOR CONFIG FILE !!!', '[intent] tampered config')


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_hash_mismatch_always_panics(t):
    """A legacy config cannot turn a hash mismatch into a prompt."""
    config = 'timeout: 0\nhash_mismatch_panic: no\n' + kernel_entry(
        t, modules=[(f'boot():/boot/m.bin#{b2(b"something else")}', None)])
    m = sb_boot(t, config, files={'/boot/m.bin': b'module contents'})
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, 'BLAKE2b hash for URI `boot():/boot/m.bin` does not match!', 'a mismatch panics regardless')


@check(ports=UEFI_PORTS, tags=['secureboot', 'dtb'])
def sb_enrolled_dtb(t):
    from cases.dtb import tree as dtb_tree
    data = dtb_tree(t, 'enrolled')
    path = 'boot():/test.dtb'
    files = {'/test.dtb': data}
    config = f'timeout: 0\nglobal_dtb: {path}#{b2(data)}\n' + kernel_entry(t)
    m = sb_boot(t, config, files=files)
    t.expect_eq(t.kernel_report(m)['dtb.marker'], 'enrolled', 'verified global DTB delivered')
    m.stop()

    config = 'timeout: 0\n' + kernel_entry(t, extra=f'dtb_path: {path}')
    m = sb_boot(t, config, files=files)
    message, _ = wait_panic(t, m)
    t.expect_eq(message, f'Secure Boot is active and URI `{path}` has no associated hash!',
                'an entry DTB requires a hash')
    m.stop()

    config = f'timeout: 0\nglobal_dtb: {path}#{b2(b"other")}\n' + kernel_entry(t)
    m = sb_boot(t, config, files=files)
    message, _ = wait_panic(t, m)
    t.expect_eq(message, f'BLAKE2b hash for URI `{path}` does not match!', 'global DTB mismatch')


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_menu_restrictions(t):
    """The editor is off whatever editor_enabled says, and the UEFI Shell key
    is gone; [intent] the branding says Secure Boot."""
    shell = t.port.shell_name
    config = 'timeout: no\neditor_enabled: yes\n' + kernel_entry(t)
    m = sb_boot(t, config, files={'/' + shell: b'not a real shell, never loaded'})
    scr = t.wait_text(m, 'ARROWS')
    text = screen_text(scr)
    t.check('E Edit' not in text, 'no editor')
    t.check('UEFI Shell' not in text, 'no UEFI Shell key')
    t.check(', Secure Boot)' in text, '[intent] branding mentions Secure Boot')
    m.press('e')
    t.check('cmdline: secure boot' not in screen_text(t.wait_text(m, 'ARROWS')), 'E does nothing')


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_unhashed_wallpaper_font_skipped(t):
    """A wallpaper or font without a hash is skipped, the defaults taking
    their place, rather than a panic."""
    font = bytes(b ^ 0xff for b in builtin_font())
    config = ('timeout: no\nwallpaper: boot():/bg.bmp\nterm_font: boot():/font.bin\n' + kernel_entry(t))
    m = sb_boot(t, config, files={'/bg.bmp': images.bmp(8, 8, [0xff0000] * 64), '/font.bin': font})
    scr = t.wait_text(m, 'ARROWS', font=Font())
    t.check('PANIC' not in screen_text(scr), 'menu shown in the built-in font')
    t.check(m.screendump().count_colour(0xff0000) == 0, 'no wallpaper drawn')


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_efi_chainload(t):
    """EFI chainloading needs no hash: the firmware checks the image's signature
    instead, booting a signed one and refusing an unsigned one."""
    need_firmware(t)
    arch = {'uefi-ia32': 'ia32', 'uefi-x86-64': 'x86_64'}.get(t.port.name, t.port.arch)
    probe = t.env.payload('efi', arch, 'efiprobe.efi')
    signed = secureboot.sign(t.env, probe, t.path('probe-signed.efi'))
    for path, data in (('/signed.efi', signed), ('/unsigned.efi', probe)):
        config = 'timeout: 0\n' + entry('Chain', protocol='efi', path=f'boot():{path}', cmdline='name:sbprobe')
        m = sb_boot(t, config, files={path: open(data, 'rb').read()})
        if path == '/signed.efi':
            m.wait_for(t.kernel_channel, 'K name=sbprobe', 60)
        else:
            msg, _ = wait_panic(t, m)
            t.check(msg.startswith('efi: LoadImage failure'), f'unsigned image refused: {msg}')
        m.stop()


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_not_enrolled(t):
    """Secure Boot restricts native loading even without an enrolled config hash."""
    config = 'timeout: no\n' + kernel_entry(t, hashed=False)
    m = sb_boot(t, config, enrolled=False)
    text = screen_text(t.wait_text(m, 'ARROWS'))
    t.check('E Edit' not in text, 'editor unavailable')
    m.press('ret')
    msg, _ = wait_panic(t, m)
    t.expect_eq(msg, 'boot: Protocol is unavailable with firmware Secure Boot', 'native protocol refused')


@check(ports=UEFI_PORTS, tags=['secureboot'])
def sb_setup_mode(t):
    """Firmware in Setup Mode, with no platform key, does not count as Secure
    Boot being active: an enrolled config hash then enforces nothing more,
    and paths need no hash."""
    config = 'timeout: no\n' + kernel_entry(t, hashed=False)
    m = sb_boot(t, config, keys=False)
    text = screen_text(t.wait_text(m, 'ARROWS'))
    t.check(', Secure Boot)' not in text, '[intent] branding without Secure Boot')
    m.press('ret')
    t.expect_eq(unescape(t.kernel_report(m)['cmdline']), 'secure boot', '[spec] a kernel without a hash boots')


@check(ports=UEFI_PORTS, tags=['secureboot', 'menu'])
def sb_without_config(t):
    """Secure Boot stops before offering a menu if the config is absent."""
    code, _ = need_firmware(t)
    for enrolled in (True, False):
        tree = Tree()
        tree.add('/EFI/BOOT/' + t.port.efi_name, HostFile(limine_efi(t, 'timeout: 0\n' if enrolled else None)))
        tree.add('/' + t.port.shell_name, b'not a real shell, never loaded')
        vars_path = secureboot.enrolled_vars(t.env, t.port, t.path(f'sbvars{enrolled}.fd'))
        m = t.boot(t.boot_disk(tree), code_file=code, vars_file=vars_path, **secureboot.machine_options(t.port))
        t.expect_eq(wait_panic(t, m)[0], 'config: Configuration file not found in authenticated boot',
                    f'a config checksum: {enrolled}')
        m.stop()


@check(ports=UEFI_PORTS, tags=['secureboot', 'linux'])
def sb_linux(t):
    """The unsigned kernel boots only with the config enrolled or Secure Boot off."""
    image = read((bzimage(t) if t.port.is_x86 else stub(t)).path)
    modules = [('/i', b'first'), ('/j', b'second initrd')]
    uris = [(f'boot():{path}#{b2(data)}', None) for path, data in modules]
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path=f'boot():/Image#{b2(image)}',
                                   cmdline='x', modules=uris)
    files = {'/Image': image, **dict(modules)}
    m = sb_boot(t, config, enrolled=False, files=files)
    message, _ = wait_panic(t, m)
    t.check(message.startswith('efi: LoadImage failure'), f'unsigned Linux image refused: {message}')
    m.stop()

    for keys, enrolled, want in ((True, True, 3), (False, True, 2), (False, False, 2)):
        m = sb_boot(t, config, enrolled=enrolled, keys=keys, files=files)
        report = x86_report(t, m) if t.port.is_x86 else stub_report(t, m)
        name = 'ramdisk.hash' if t.port.is_x86 else 'initrd.hash'
        t.expect_eq(hexint(report, name), int(fnv1a(initrd_image(modules)), 16), 'native initrd contents')
        # LoongArch has no Secure Boot field in the handoff.
        if t.port.arch != 'loongarch64':
            field = 'bp.secure_boot' if t.port.is_x86 else 'chosen.linux,uefi-secure-boot'
            t.expect_eq(hexint(report, field), want, f'keys: {keys}, enrolled: {enrolled}')
        m.stop()


@check(ports=UEFI_PORTS, tags=['secureboot', 'linux'])
def sb_linux_modules(t):
    """An authenticated config requires a matching hash for every Linux module."""
    image = read((bzimage(t) if t.port.is_x86 else stub(t)).path)
    for uri, message in (('boot():/i', 'Secure Boot is active and URI `boot():/i` has no associated hash!'),
                         (f'boot():/i#{b2(b"other")}', 'BLAKE2b hash for URI `boot():/i` does not match!')):
        config = 'timeout: 0\n' + entry(
            'Linux', protocol='linux', path=f'boot():/Image#{b2(image)}', cmdline='x', modules=[(uri, None)])
        m = sb_boot(t, config, files={'/Image': image, '/i': b'a module'})
        t.expect_eq(wait_panic(t, m)[0], message, message)
        m.stop()


@check(ports=['uefi-ia32', 'uefi-x86-64'], tags=['secureboot', 'linux', 'tpm'])
def sb_linux_empty_initrd(t):
    """An empty module is hashed and measured but takes no space in the handoff."""
    from cases.tpm import tpm_firmware
    tpm_firmware(t)
    image = bytearray(read(bzimage(t).path))
    image[0x22c:0x230] = b'\xff' * 4  # initrd_addr_max
    config = 'timeout: 0\n' + entry('Linux', protocol='linux', path=f'boot():/Image#{b2(image)}',
                                   modules=[(f'boot():/empty#{b2(b"")}', None)])
    m = sb_boot(t, config, files={'/Image': bytes(image), '/empty': b''}, tpm=t.software_tpm())
    report = x86_report(t, m)
    t.expect_eq((hexint(report, 'bp.ramdisk_image'), hexint(report, 'bp.ramdisk_size')), (0, 0),
                'no ramdisk for an empty module')
