#include <stddef.h>
#include <stdbool.h>
#include <stdnoreturn.h>
#include <lib/print.h>
#include <lib/real.h>
#include <lib/trace.h>
#if defined(UEFI)
#   include <efi.h>
#endif
#include <lib/misc.h>
#include <lib/getchar.h>
#include <lib/gterm.h>
#include <lib/term.h>
#include <mm/pmm.h>
#include <menu.h>
#include <drivers/mouse.h>

noreturn void panic(bool allow_menu, const char *fmt, ...) {
    va_list args;

    va_start(args, fmt);

#if defined(UEFI)
    // Don't return to the menu under measured or authenticated boot: a partial
    // boot may have dirtied the PCRs, and authenticated boot never falls back
    // to an interactive menu after a failure.
    if (measured_boot || misc_firmware_secure_boot) {
        allow_menu = false;
    }
#endif

    quiet = false;

    // Lift the pointer sprite off the screen before printing over it.
    if (
#if defined(BIOS)
      stage3_loaded == true
#else
      true
#endif
      ) {
        mouse_erase_pointer();
    }

#if defined(BIOS)
    bool no_terminal = stage3_loaded && term_backend == _NOT_READY;
#elif defined(UEFI)
    bool no_terminal = term_backend == _NOT_READY;
#endif

    if (no_terminal) {
        term_fallback();
    }

    // Set on what term_fallback() installed, not on what it replaced.
    FOR_TERM(TERM->autoflush = true);

#if defined(UEFI)
    // The fallback draws over whatever the firmware left on its console,
    // which a message written from the top corner would run into.
    if (term_backend == FALLBACK && !efi_boot_services_exited) {
        print("\e[2J\e[H");
    }
#elif defined(BIOS)
    // What took the terminal down may have set a graphics mode, where the
    // fallback's text would not show. Clearing its screen sets a text mode.
    if (no_terminal) {
        FOR_TERM(TERM->clear(TERM, true));
    }
#endif

    if (
#if defined(BIOS)
      stage3_loaded == true &&
#endif
      term_backend != FALLBACK) {
        print("\033[31mPANIC\033[37;1m\033[0m: ");
    } else {
        print("PANIC: ");
    }
    vprint(fmt, args);

    va_end(args);

    print("\n");
    print_stacktrace(NULL);

    if (
#if defined(BIOS)
      stage3_loaded == true &&
#elif defined(UEFI)
      efi_boot_services_exited == false &&
#endif
      allow_menu == true) {
        print("Press a key to return to %s.", booting_from_editor ? "editor" : "menu");

        getchar();

        // This fixes a crash
        term_notready();

        menu(false);
/*
        fb_clear(&fbinfo);

        // release all uefi memory and return to firmware
        pmm_release_uefi_mem();
        gBS->Exit(efi_image_handle, EFI_ABORTED, 0, NULL);
*/
    } else {
#if defined(BIOS)
        print("Press CTRL+ALT+DEL to reboot.");
        // A mouse packet that nobody reads would hold up the keyboard.
        if (stage3_loaded) {
            mouse_stop();
        }
        rm_hcf();
#elif defined(UEFI)
        print("System halted.");
        for (;;) {
#if defined(__x86_64__) || defined(__i386__)
            asm ("hlt");
#elif defined(__aarch64__) || defined(__riscv)
            asm ("wfi");
#elif defined(__loongarch64)
            asm ("idle 0");
#else
#error Unknown architecture
#endif
        }
#endif
    }
}
