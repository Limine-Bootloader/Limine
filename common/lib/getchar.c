#include <stdint.h>
#include <stddef.h>
#include <limits.h>
#include <lib/getchar.h>
#include <lib/misc.h>
#include <lib/term.h>
#include <lib/print.h>
#include <menu.h>
#if defined(BIOS)
#  include <lib/real.h>
#elif defined(UEFI)
#  include <efi.h>
#endif
#include <drivers/mouse.h>
#include <drivers/serial.h>
#include <sys/cpu.h>

static const char qwerty_to_dvorak[128] = {
    ['q']='\'', ['w']=',', ['e']='.', ['r']='p', ['t']='y',
    ['y']='f', ['u']='g', ['i']='c', ['o']='r', ['p']='l',
    ['[']='/', [']']='=', ['\\']='\\', ['a']='a', ['s']='o',
    ['d']='e', ['f']='u', ['g']='i', ['h']='d', ['j']='h',
    ['k']='t', ['l']='n', [';']='s', ['\'']='-', ['z']=';', ['x']='q',
    ['c']='j', ['v']='k', ['b']='x', ['n']='b', ['m']='m',
    [',']='w', ['.']='v', ['/']='z',

    ['Q']='\"', ['W']='<', ['E']='>', ['R']='P', ['T']='Y',
    ['Y']='F', ['U']='G', ['I']='C', ['O']='R', ['P']='L',
    ['{']='?', ['}']='+', ['|']='|', ['A']='A', ['S']='O',
    ['D']='E', ['F']='U', ['G']='I', ['H']='D', ['J']='H',
    ['K']='T', ['L']='N', [':']='S', ['"']='_', ['Z']=':', ['X']='Q',
    ['C']='J', ['V']='K', ['B']='X', ['N']='B', ['M']='M',
    ['<']='W', ['>']='V', ['?']='Z',

    ['`']='`', ['1']='1', ['2']='2', ['3']='3', ['4']='4',
    ['5']='5', ['6']='6', ['7']='7', ['8']='8', ['9']='9',
    ['0']='0', ['-']='[', ['=']=']',

    ['~']='~', ['!']='!', ['@']='@', ['#']='#', ['$']='$',
    ['%']='%', ['^']='^', ['&']='&', ['*']='*', ['(']='(',
    [')']=')', ['_']='{', ['+']='}',
};

static const unsigned char qwerty_to_azerty[128] = {
    ['q']='a', ['w']='z', ['e']='e', ['r']='r', ['t']='t',
    ['y']='y', ['u']='u', ['i']='i', ['o']='o', ['p']='p',
    ['[']='^', [']']='$', ['\\']='\\', ['a']='q', ['s']='s',
    ['d']='d', ['f']='f', ['g']='g', ['h']='h', ['j']='j',
    ['k']='k', ['l']='l', [';']='m', ['\'']='\xF9', ['z']='w', ['x']='x',
    ['c']='c', ['v']='v', ['b']='b', ['n']='n', ['m']=',',
    [',']=';', ['.']=':', ['/']='!',

    ['Q']='A', ['W']='Z', ['E']='E', ['R']='R', ['T']='T',
    ['Y']='Y', ['U']='U', ['I']='I', ['O']='O', ['P']='P',
    ['|']='|', ['A']='Q', ['S']='S',
    ['D']='D', ['F']='F', ['G']='G', ['H']='H', ['J']='J',
    ['K']='K', ['L']='L', [':']='M', ['"']='%', ['Z']='W', ['X']='X',
    ['C']='C', ['V']='V', ['B']='B', ['N']='N', ['M']='?',
    ['<']='.', ['>']='/', ['?']='\xA7',

    ['`']='\xB2', ['1']='&', ['2']='\xE9', ['3']='\"', ['4']='\'',
    ['5']='(', ['6']='-', ['7']='\xE8', ['8']='_', ['9']='\xE7',
    ['0']='\xE0', ['-']=')', ['=']='=',

    ['!']='1', ['@']='2', ['#']='3', ['$']='4', ['%']='5',
    ['^']='6', ['&']='7', ['*']='8', ['(']='9', [')']='0',
    ['_']='\xB0', ['+']='+',
};

static const unsigned char qwerty_to_qwertz[128] = {
    ['q']='q', ['w']='w', ['e']='e', ['r']='r', ['t']='t',
    ['y']='z', ['u']='u', ['i']='i', ['o']='o', ['p']='p',
    ['[']='\xFC', [']']='+', ['\\']='#', ['a']='a', ['s']='s',
    ['d']='d', ['f']='f', ['g']='g', ['h']='h', ['j']='j',
    ['k']='k', ['l']='l', [';']='\xF6', ['\'']='\xE4', ['z']='y', ['x']='x',
    ['c']='c', ['v']='v', ['b']='b', ['n']='n', ['m']='m',
    [',']=',', ['.']='.', ['/']='-',

    ['Q']='Q', ['W']='W', ['E']='E', ['R']='R', ['T']='T',
    ['Y']='Z', ['U']='U', ['I']='I', ['O']='O', ['P']='P',
    ['{']='\xDC', ['}']='*', ['|']='\'', ['A']='A', ['S']='S',
    ['D']='D', ['F']='F', ['G']='G', ['H']='H', ['J']='J',
    ['K']='K', ['L']='L', [':']='\xD6', ['"']='\xC4', ['Z']='Y', ['X']='X',
    ['C']='C', ['V']='V', ['B']='B', ['N']='N', ['M']='M',
    ['<']=';', ['>']=':', ['?']='_',

    ['`']='^', ['1']='1', ['2']='2', ['3']='3', ['4']='4',
    ['5']='5', ['6']='6', ['7']='7', ['8']='8', ['9']='9',
    ['0']='0', ['-']='\xDF', ['=']='\xB4',

    ['~']='\xB0', ['!']='!', ['@']='"', ['#']='\xA7', ['$']='$',
    ['%']='%', ['^']='&', ['&']='/', ['*']='(', ['(']=')',
    [')']='=', ['_']='?', ['+']='`',
};

static void append_input_sequence_digit(int *value, int digit) {
    if (*value >= 0 && *value <= (INT_MAX - digit) / 10) {
        *value = *value * 10 + digit;
    } else {
        *value = -1;
    }
}

static int input_sequence_key(int final, int param) {
    switch (final) {
        case 'A': {
            return GETCHAR_CURSOR_UP;
        }
        case 'B': {
            return GETCHAR_CURSOR_DOWN;
        }
        case 'C': {
            return GETCHAR_CURSOR_RIGHT;
        }
        case 'D': {
            return GETCHAR_CURSOR_LEFT;
        }
        case 'F': {
            return GETCHAR_END;
        }
        case 'H': {
            return GETCHAR_HOME;
        }
    }

    // rxvt sends `$`, `^`, or `@` in place of `~` when Shift, Ctrl, or both
    // are held.
    if (final != '~' && final != '$' && final != '^' && final != '@') {
        return 0;
    }

    switch (param) {
        case 1:
        case 7: {
            return GETCHAR_HOME;
        }
        case 3: {
            return GETCHAR_DELETE;
        }
        case 4:
        case 8: {
            return GETCHAR_END;
        }
        case 5: {
            return GETCHAR_PGUP;
        }
        case 6: {
            return GETCHAR_PGDOWN;
        }
        case 21: {
            return GETCHAR_F10;
        }
    }

    return 0;
}

int getchar(void) {
    for (;;) {
        int ret = pit_sleep_and_quit_on_keypress(65535);
        if (ret != 0) {
            return ret;
        }
    }
}

int getchar_internal(uint8_t scancode, uint8_t ascii, uint32_t shift_state) {
#if defined(BIOS)
    // The keypad shares scan codes with the navigation keys.
    if (scancode >= 0x47 && scancode <= 0x53
     && ((ascii >= '0' && ascii <= '9') || ascii == '.')) {
        return ascii;
    }
#endif
    switch (scancode) {
#if defined(BIOS)
        case 0x44:
            return GETCHAR_F10;
        case 0x4b:
            return GETCHAR_CURSOR_LEFT;
        case 0x4d:
            return GETCHAR_CURSOR_RIGHT;
        case 0x48:
            return GETCHAR_CURSOR_UP;
        case 0x50:
            return GETCHAR_CURSOR_DOWN;
        case 0x53:
            return GETCHAR_DELETE;
        case 0x4f:
            return GETCHAR_END;
        case 0x47:
            return GETCHAR_HOME;
        case 0x49:
            return GETCHAR_PGUP;
        case 0x51:
            return GETCHAR_PGDOWN;
        case 0x01:
            return GETCHAR_ESCAPE;
#elif defined(UEFI)
        case EFI_SCAN_F10: {
            return GETCHAR_F10;
        }
        case EFI_SCAN_LEFT: {
            return GETCHAR_CURSOR_LEFT;
        }
        case EFI_SCAN_RIGHT: {
            return GETCHAR_CURSOR_RIGHT;
        }
        case EFI_SCAN_UP: {
            return GETCHAR_CURSOR_UP;
        }
        case EFI_SCAN_DOWN: {
            return GETCHAR_CURSOR_DOWN;
        }
        case EFI_SCAN_DELETE: {
            return GETCHAR_DELETE;
        }
        case EFI_SCAN_END: {
            return GETCHAR_END;
        }
        case EFI_SCAN_HOME: {
            return GETCHAR_HOME;
        }
        case EFI_SCAN_PAGE_UP: {
            return GETCHAR_PGUP;
        }
        case EFI_SCAN_PAGE_DOWN: {
            return GETCHAR_PGDOWN;
        }
        case EFI_SCAN_ESC: {
            return GETCHAR_ESCAPE;
        }
#endif
    }
    switch (ascii) {
        case '\n':
        case '\r':
            return '\n';
        case '\b':
            return '\b';
        case '\t':
            return '\t';
    }

    // Ctrl+<letter> arrives either as the letter plus a Ctrl shift state, or
    // (commonly) as the bare control code 0x01-0x1a; handle both.
    uint8_t ctrl_char = 0;
    if (ascii >= 0x01 && ascii <= 0x1a) {
        ctrl_char = ascii | 0x60;
    } else if (shift_state & (GETCHAR_LCTRL | GETCHAR_RCTRL)) {
        ctrl_char = ascii;
    }
    switch (ctrl_char) {
    case 'a': return GETCHAR_HOME;
    case 'e': return GETCHAR_END;
    case 'p': return GETCHAR_CURSOR_UP;
    case 'n': return GETCHAR_CURSOR_DOWN;
    case 'b': return GETCHAR_CURSOR_LEFT;
    case 'f': return GETCHAR_CURSOR_RIGHT;
    case 'x': return GETCHAR_F10;
    default: break;
    }

    // Guard against non-printable values
    if (ascii < 0x20 || ascii > 0x7e) {
        return -1;
    }

    if (current_keyboard_layout == KEYBOARD_LAYOUT_DVORAK && qwerty_to_dvorak[(uint8_t)ascii] != 0) {
        return qwerty_to_dvorak[(uint8_t)ascii];
    } else if (current_keyboard_layout == KEYBOARD_LAYOUT_AZERTY && qwerty_to_azerty[(uint8_t)ascii] != 0) {
        return qwerty_to_azerty[(uint8_t)ascii];
    } else if (current_keyboard_layout == KEYBOARD_LAYOUT_QWERTZ && qwerty_to_qwertz[(uint8_t)ascii] != 0) {
        return qwerty_to_qwertz[(uint8_t)ascii];
    }

    return ascii;
}

#if defined(BIOS)
int _pit_sleep_and_quit_on_keypress(uint32_t ticks, uint32_t aux_poll,
                                    uint64_t tsc_deadline);

// XXX: sync with lib/sleep.asm_bios_ia32.
#define PIT_SLEEP_AUX_BREAK (-100)

// BDA tick counter at 0x46c wraps at midnight.
#define BDA_TICKS_PER_DAY 0x1800b0

static int input_sequence(bool ss3) {
    int val = 0;
    bool first_param = true;

    for (;;) {
        int ret = -1;
        size_t retries = 0;

        while (ret == -1 && retries < 1000000) {
            ret = serial_in();
            retries++;
        }
        if (ret == -1) {
            return 0;
        }

        // Parameter bytes are 0x30-0x3f (ECMA-48 5.4), SS3 takes none, and
        // parameters past the first only add modifiers.
        if (ss3 || ret < 0x30 || ret > 0x3f) {
            return input_sequence_key(ret, val);
        }

        if (ret > '9') {
            first_param = false;
        } else if (first_param) {
            append_input_sequence_digit(&val, ret - '0');
        }
    }
}

static int serial_input(void) {
    int ret = serial_in();

    if (ret == -1) {
        return 0;
    }

again:
    switch (ret) {
        case '\r':
            return '\n';
        case 0x1b:
            stall(10);
            ret = serial_in();
            if (ret == -1) {
                return GETCHAR_ESCAPE;
            }
            if (ret == '[' || ret == 'O') {
                return input_sequence(ret == 'O');
            }
            goto again;
        case 0x7f:
            return '\b';
    }

    return ret;
}

static int sleep_ms_core(uint64_t milliseconds, bool deliver_mouse) {
    uint64_t ticks64 = milliseconds > (UINT64_MAX - 999) / 18
                     ? UINT64_MAX
                     : (milliseconds * 18 + 999) / 1000;
    uint32_t ticks = ticks64 > UINT32_MAX ? UINT32_MAX : ticks64;

    if (ticks == 0) {
        return 0;
    }

    uint64_t tsc_deadline = rdtsc_deadline(milliseconds > UINT64_MAX / 1000
                                         ? UINT64_MAX
                                         : milliseconds * 1000);

    // Hand over mouse state accumulated while nobody was listening (e.g. a
    // pointer position preserved across a menu re-entry) before blocking.
    if (deliver_mouse && mouse_state_pending()) {
        return GETCHAR_MOUSE;
    }

    // When the mouse is active its packets are always consumed, even for
    // keyboard-only waits.
    bool aux_poll = mouse_present();

    if (!serial && !aux_poll) {
        return _pit_sleep_and_quit_on_keypress(ticks, 0, tsc_deadline);
    }

    uint32_t start = mmind(0x46c);
    uint32_t elapsed = 0;

    for (;;) {
        uint32_t remaining = ticks - elapsed;
        int ret = _pit_sleep_and_quit_on_keypress(serial && remaining > 1 ? 1 : remaining,
                                                  aux_poll, tsc_deadline);

        if (ret == PIT_SLEEP_AUX_BREAK) {
            int ev = mouse_process_pending();
            if (deliver_mouse && ev != 0) {
                return GETCHAR_MOUSE;
            }
        } else if (ret != 0) {
            return ret;
        }

        if (serial) {
            ret = serial_input();
            if (ret != 0) {
                return ret;
            }
        }

        if (rdtsc_deadline_expired(tsc_deadline)) {
            return 0;
        }

        uint32_t now = mmind(0x46c);
        elapsed = now >= start ? now - start
                : now + (uint32_t)(BDA_TICKS_PER_DAY - start);
        if (elapsed >= ticks) {
            return 0;
        }
    }
}

int pit_sleep_ms_and_quit_on_keypress(uint64_t milliseconds) {
    return sleep_ms_core(milliseconds, false);
}

int pit_sleep_ms_and_quit_on_input(uint64_t milliseconds) {
    return sleep_ms_core(milliseconds, true);
}

int pit_sleep_and_quit_on_keypress(int seconds) {
    return pit_sleep_ms_and_quit_on_keypress((uint64_t)seconds * 1000);
}
#endif

#if defined(UEFI)
// Each keyboard can expose both SimpleTextInputEx and SimpleTextInput.
#define MAX_INPUT_SOURCES 32
#define MOUSE_POLL_MS 10

struct input_source {
    struct efi_simple_text_input_ex_protocol *exproto;
    struct efi_simple_text_input_protocol *sproto;
    efi_event event;
    size_t empty_reads;
};

static struct efi_guid exproto_guid = EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID;
static struct efi_guid sproto_guid = EFI_SIMPLE_TEXT_INPUT_PROTOCOL_GUID;

static void add_input_source(
    struct input_source *sources,
    size_t *count,
    struct efi_simple_text_input_ex_protocol *exproto,
    struct efi_simple_text_input_protocol *sproto
) {
    if (*count == MAX_INPUT_SOURCES || (exproto == NULL && sproto == NULL)) {
        return;
    }
    efi_event event = exproto != NULL ? exproto->wait_for_key_ex : sproto->wait_for_key;
    if (event == NULL) {
        return;
    }
    for (size_t i = 0; i < *count; i++) {
        if (sources[i].exproto == exproto && sources[i].sproto == sproto) {
            return;
        }
    }
    sources[(*count)++] = (struct input_source){
        .exproto = exproto,
        .sproto = sproto,
        .event = event
    };
}

static void add_input_handle(
    struct input_source *sources,
    size_t *count,
    efi_handle handle,
    struct efi_guid *guid
) {
    void *proto;
    if (gBS->handle_protocol(handle, guid, &proto) != EFI_SUCCESS) {
        return;
    }
    if (guid == &exproto_guid) {
        add_input_source(sources, count, proto, NULL);
    } else {
        add_input_source(sources, count, NULL, proto);
    }
}

static size_t collect_input_sources(struct input_source *sources) {
    size_t count = 0;

    // Give ConIn the first chance to drain its devices. Some firmware leaves a
    // working keyboard detached from the console altogether.
    if (gST->console_in_handle != NULL) {
        add_input_handle(sources, &count, gST->console_in_handle, &exproto_guid);
        add_input_handle(sources, &count, gST->console_in_handle, &sproto_guid);
    }
    add_input_source(sources, &count, NULL, gST->con_in);

    struct efi_guid *guids[] = { &exproto_guid, &sproto_guid };
    for (size_t i = 0; i < SIZEOF_ARRAY(guids); i++) {
        size_t handle_count;
        efi_handle *handles;
        efi_status status = gBS->locate_handle_buffer(
            EFI_BY_PROTOCOL, guids[i], NULL, &handle_count, &handles
        );
        if (status != EFI_SUCCESS || handles == NULL) {
            continue;
        }
        for (size_t j = 0; j < handle_count && count < MAX_INPUT_SOURCES; j++) {
            add_input_handle(sources, &count, handles[j], guids[i]);
        }
        gBS->free_pool(handles);
    }
    return count;
}

static size_t prepare_input_events(
    const struct input_source *sources,
    size_t source_count,
    efi_event *events
) {
    size_t count = 0;
    for (size_t i = 0; i < source_count; i++) {
        efi_event event = sources[i].event;
        if (event == NULL) {
            continue;
        }
        size_t j = 0;
        while (j < count && events[j] != event) {
            j++;
        }
        if (j == count) {
            events[count++] = event;
        }
    }
    return count;
}

static efi_status read_key(const struct input_source *src, struct efi_key_data *kd) {
    *kd = (struct efi_key_data){ 0 };
    efi_status status;
    if (src->exproto != NULL) {
        status = src->exproto->read_key_stroke_ex(src->exproto, kd);
    } else {
        status = src->sproto->read_key_stroke(src->sproto, &kd->key);
    }
    if (status == EFI_SUCCESS && kd->key.scan_code == 0 && kd->key.unicode_char == 0) {
        return EFI_NOT_READY;
    }
    return status;
}

// WaitForEvent consumes the signal. Try every reader sharing it before waiting
// again, including SimpleTextInput on the same handle.
static struct input_source *read_input_event(
    struct input_source *sources,
    size_t source_count,
    efi_event event,
    struct efi_key_data *kd
) {
    for (size_t i = 0; i < source_count; i++) {
        struct input_source *src = &sources[i];
        if (src->event != event) {
            continue;
        }
        efi_status status = read_key(src, kd);
        if (status == EFI_SUCCESS) {
            src->empty_reads = 0;
            return src;
        }

        // A spurious wakeup is possible even on a working console. A
        // permanently signalled event would starve all later events.
        if (status != EFI_NOT_READY || ++src->empty_reads >= 4) {
            src->event = NULL;
        }
    }
    return NULL;
}

static efi_event start_input_timer(uint64_t milliseconds, uint32_t type) {
    efi_event timer;
    efi_status status = gBS->create_event(EFI_EVT_TIMER, EFI_TPL_CALLBACK, NULL, NULL, &timer);
    if (status != EFI_SUCCESS) {
        return NULL;
    }
    uint64_t ticks = milliseconds > UINT64_MAX / 10000 ? UINT64_MAX : milliseconds * 10000;
    if (gBS->set_timer(timer, type, ticks) != EFI_SUCCESS) {
        gBS->close_event(timer);
        return NULL;
    }
    return timer;
}

// The firmware's console can pass on what a terminal sent as one sequence over
// several of its polls of the serial line, so the next key of a sequence is
// waited for rather than taken to be missing. EFI_TIMEOUT if none comes.
static efi_status read_sequence_key(const struct input_source *src, struct efi_key_data *kd) {
    efi_event events[] = { src->event, start_input_timer(100, EFI_TIMER_RELATIVE) };
    if (events[1] == NULL) {
        return EFI_TIMEOUT;
    }

    size_t which = SIZE_MAX;
    efi_status status = gBS->wait_for_event(2, events, &which);
    gBS->close_event(events[1]);
    if (status != EFI_SUCCESS || which != 0) {
        return EFI_TIMEOUT;
    }
    return read_key(src, kd);
}

static int input_sequence(bool ss3, const struct input_source *src) {
    struct efi_key_data kd;
    int val = 0;
    bool first_param = true;

    for (;;) {
        efi_status status = read_sequence_key(src, &kd);
        if (status != EFI_SUCCESS) {
            return 0;
        }

        // Parameter bytes are 0x30-0x3f (ECMA-48 5.4), SS3 takes none, and
        // parameters past the first only add modifiers.
        if (ss3 || kd.key.unicode_char < 0x30 || kd.key.unicode_char > 0x3f) {
            return input_sequence_key(kd.key.unicode_char, val);
        }

        if (kd.key.unicode_char > '9') {
            first_param = false;
        } else if (first_param) {
            append_input_sequence_digit(&val, kd.key.unicode_char - '0');
        }
    }
}

// If a timer or WaitForEvent fails, keep accepting input and bound the wait
// even when no events fire. The mouse timer would be at index count.
static size_t poll_input_events(
    const efi_event *events,
    size_t count,
    size_t timer_idx,
    bool poll_mouse,
    uint64_t *milliseconds
) {
    while (*milliseconds != 0) {
        gBS->stall(1000);
        (*milliseconds)--;
        for (size_t i = 0; i < count; i++) {
            if (events[i] != NULL && gBS->check_event(events[i]) == EFI_SUCCESS) {
                return i;
            }
        }
        if (poll_mouse && *milliseconds % MOUSE_POLL_MS == 0) {
            return count;
        }
    }
    return timer_idx;
}

static int sleep_ms_core(uint64_t milliseconds, bool deliver_mouse) {
    // Hand over mouse state accumulated while nobody was listening (e.g. a
    // pointer position preserved across a menu re-entry) before blocking.
    if (deliver_mouse && mouse_state_pending()) {
        return GETCHAR_MOUSE;
    }

    struct input_source sources[MAX_INPUT_SOURCES];
    size_t source_count = collect_input_sources(sources);
    efi_event pointers[2] = { 0 };
    bool poll_mouse = deliver_mouse && mouse_get_efi_events(pointers);
    efi_event timer = start_input_timer(milliseconds, EFI_TIMER_RELATIVE);
    efi_event mouse_timer = poll_mouse
                          ? start_input_timer(MOUSE_POLL_MS, EFI_TIMER_PERIODIC)
                          : NULL;
    bool poll = timer == NULL || (poll_mouse && mouse_timer == NULL);
    int ret = 0;

    // Check the original timer on retries too. A stream of ignored keys can
    // otherwise keep winning over it in WaitForEvent.
    do {
        efi_event events[MAX_INPUT_SOURCES + 2 + SIZEOF_ARRAY(pointers)];
        size_t timer_idx = prepare_input_events(sources, source_count, events);
        size_t count = timer_idx;
        events[count++] = timer;
        for (size_t i = 0; i < SIZEOF_ARRAY(pointers); i++) {
            if (pointers[i] != NULL) {
                events[count++] = pointers[i];
            }
        }

        size_t which = SIZE_MAX;
        size_t mouse_idx = count;
        if (poll) {
            which = poll_input_events(events, count, timer_idx, poll_mouse, &milliseconds);
        } else {
            if (poll_mouse) {
                events[count++] = mouse_timer;
            }
            efi_status status = gBS->wait_for_event(count, events, &which);
            if (status == EFI_INVALID_PARAMETER && which < mouse_idx && which != timer_idx) {
                // UEFI 2.11 section 7.1.5 identifies the offending event.
                efi_event bad = events[which];
                for (size_t i = 0; i < source_count; i++) {
                    if (sources[i].event == bad) {
                        sources[i].event = NULL;
                    }
                }
                for (size_t i = 0; i < SIZEOF_ARRAY(pointers); i++) {
                    if (pointers[i] == bad) {
                        pointers[i] = NULL;
                    }
                }
                continue;
            }
            if (status != EFI_SUCCESS || which >= count) {
                poll = true;
                continue;
            }
        }

        if (which == timer_idx) {
            break;
        }
        if (which == mouse_idx) {
            if (mouse_poll_efi() != 0) {
                ret = GETCHAR_MOUSE;
                break;
            }
            continue;
        }
        if (which > timer_idx) {
            for (size_t i = 0; i < SIZEOF_ARRAY(pointers); i++) {
                if (pointers[i] == events[which] && mouse_handle_efi_event(i) != 0) {
                    ret = GETCHAR_MOUSE;
                    goto out;
                }
            }
            continue;
        }

        struct efi_key_data kd;
        struct input_source *src = read_input_event(sources, source_count, events[which], &kd);
        if (src == NULL) {
            continue;
        }
        if (kd.key.scan_code == EFI_SCAN_ESC) {
            efi_status status = read_sequence_key(src, &kd);
            if (status == EFI_SUCCESS
             && (kd.key.unicode_char == '[' || kd.key.unicode_char == 'O')) {
                ret = input_sequence(kd.key.unicode_char == 'O', src);
                break;
            }
            // Any other key that comes right after Esc takes its place.
            if (status != EFI_SUCCESS || kd.key.scan_code == EFI_SCAN_ESC) {
                ret = GETCHAR_ESCAPE;
                break;
            }
        }
        if ((kd.key_state.key_shift_state & EFI_SHIFT_STATE_VALID) == 0) {
            kd.key_state.key_shift_state = 0;
        }
        if (serial && kd.key.scan_code == 0x08) {
            ret = '\b';
            break;
        }

        // Narrowing a wider code would alias an unrelated key.
        if (kd.key.scan_code <= 0xff && kd.key.unicode_char <= 0xff) {
            int key = getchar_internal(
                kd.key.scan_code, kd.key.unicode_char, kd.key_state.key_shift_state
            );
            if (key != -1) {
                ret = key;
                break;
            }
        }
    } while (timer == NULL || gBS->check_event(timer) != EFI_SUCCESS);

out:
    if (mouse_timer != NULL) {
        gBS->close_event(mouse_timer);
    }
    if (timer != NULL) {
        gBS->close_event(timer);
    }
    return ret;
}

// A device that sleep_ms_core() gave up on may have a key yet, so it is asked
// again every second.
static int sleep_ms(uint64_t milliseconds, bool deliver_mouse) {
    int ret;
    do {
        uint64_t slice = MIN(milliseconds, (uint64_t)1000);
        ret = sleep_ms_core(slice, deliver_mouse);
        milliseconds -= slice;
    } while (ret == 0 && milliseconds != 0);
    return ret;
}

int pit_sleep_ms_and_quit_on_keypress(uint64_t milliseconds) {
    return sleep_ms(milliseconds, false);
}

int pit_sleep_ms_and_quit_on_input(uint64_t milliseconds) {
    return sleep_ms(milliseconds, true);
}

int pit_sleep_and_quit_on_keypress(int seconds) {
    return pit_sleep_ms_and_quit_on_keypress((uint64_t)seconds * 1000);
}
#endif
