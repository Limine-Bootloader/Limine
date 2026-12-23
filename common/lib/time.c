#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <lib/time.h>
#if defined(BIOS)
#  include <lib/real.h>
#elif defined(UEFI)
#  include <efi.h>
#endif
#include <lib/misc.h>
#include <sys/cpu.h>

// Julian date calculation from https://en.wikipedia.org/wiki/Julian_day
static int get_jdn(int days, int months, int years) {
    return (1461 * (years + 4800 + (months - 14)/12))/4 + (367 *
           (months - 2 - 12 * ((months - 14)/12)))/12 -
           (3 * ((years + 4900 + (months - 14)/12)/100))/4
           + days - 32075;
}

static uint64_t get_unix_epoch(uint8_t seconds, uint8_t minutes, uint8_t  hours,
                               uint8_t days,    uint8_t months,  uint16_t years) {
    int64_t jdn_current = get_jdn(days, months, years);
    int64_t jdn_1970    = get_jdn(1, 1, 1970);

    int64_t jdn_diff = jdn_current - jdn_1970;
    int64_t epoch = jdn_diff * (60 * 60 * 24) + hours * 3600
                  + minutes * 60 + seconds;
    if (epoch < 0) {
        return 0;
    }

    return epoch;
}

#if defined(BIOS)
// Carry means that the clock is not running or in the middle of an update
// (Ralf Brown's Interrupt List 61, INT 1Ah AH=02h), which takes about 2ms.
static bool read_clock(uint32_t function, struct rm_regs *r) {
    for (size_t i = 0; i < 10; i++) {
        *r = (struct rm_regs){ .eax = function };
        rm_int(0x1a, r, r);
        if ((r->eflags & EFLAGS_CF) == 0) {
            return true;
        }
        stall(1000);
    }
    return false;
}

uint64_t time(void) {
    struct rm_regs r;

again:
    if (!read_clock(0x0400, &r)) {
        return 0;
    }

    uint8_t  day    = bcd_to_int( r.edx & 0x00ff);
    uint8_t  month  = bcd_to_int((r.edx & 0xff00) >> 8);
    uint16_t year   = bcd_to_int( r.ecx & 0x00ff) +
    /* century */     bcd_to_int((r.ecx & 0xff00) >> 8) * 100;

    if (!read_clock(0x0200, &r)) {
        return 0;
    }

    uint8_t second  = bcd_to_int((r.edx & 0xff00) >> 8);
    uint8_t minute  = bcd_to_int( r.ecx & 0x00ff);
    uint8_t hour    = bcd_to_int((r.ecx & 0xff00) >> 8);

    // Check RTC day wraparound
    if (!read_clock(0x0400, &r)) {
        return 0;
    }
    if (bcd_to_int(r.edx & 0x00ff) != day) {
        goto again;
    }

    return get_unix_epoch(second, minute, hour, day, month, year);
}
#endif

#if defined(UEFI)
uint64_t time(void) {
    struct efi_time time;
    efi_status status = gRT->get_time(&time, NULL);

    if (status != 0) {
        return 0;
    }

    // TimeZone is ignored and the clock taken to hold UTC: nothing keeps
    // the zone in step with the clock, and EDK2's PL031 and virtual RTC
    // libraries apply it with the opposite sign to the spec.
    return get_unix_epoch(time.second, time.minute, time.hour,
                          time.day, time.month, time.year);
}
#endif
