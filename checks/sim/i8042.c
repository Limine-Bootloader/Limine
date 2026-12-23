// BIOS Limine's setting up of a PS/2 mouse, common/drivers/mouse.c, run on a
// simulated keyboard controller while keys are typed, the first arriving
// before each of its port accesses in turn. Each scenario reports
// "K name=runs failures", and what the first failure was.

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct rm_regs {
    uint32_t eax;
};

static uint8_t inb(uint16_t port);
static void outb(uint16_t port, uint8_t value);
static void stall(uint64_t us);
static void rm_int(uint8_t int_no, struct rm_regs *out_regs, struct rm_regs *in_regs);

// What of the menu the mouse code reaches.
#define no_unwind
static bool mouse_active, moved_pending, pointer_shown, left_down, right_down;
static size_t terms_i = 1;

static bool mouse_config_disabled(void) {
    return false;
}

static void reset_transient_state(void) {}

static void place_pointer(void) {}

static void init_backings(void) {}

static void free_backings(void) {}

static void mouse_erase_pointer(void) {}

bool mouse_init(void);
void mouse_deinit(void);
void mouse_flush(void);

#include <mouse_i8042.h>

#define CB_IRQ1 0x01
#define CB_KEYBOARD_OFF 0x10
#define CB_AUX_OFF 0x20

// The longest a byte takes on the wire, and a device to answer, in us.
#define FRAME_TIME 1100
#define ANSWER_TIME 500

struct machine {
    // As the firmware leaves it.
    uint8_t command_byte;
    bool mouse;
    // The firmware left the mouse reporting, and it is moved all the time.
    bool moving;
    // When a key pressed beforehand arrives, or 0 for none.
    uint64_t early_key;
    // The BIOS disables the keyboard, and enables it, around reading a key.
    bool bios_gates;
    // The controller knows no commands that disable the keyboard and enable
    // it.
    bool ignores_gating;
};

struct fifo {
    uint8_t bytes[64];
    size_t head, tail;
};

static struct machine m;
static uint64_t now;
static size_t accesses;
static uint8_t command_byte;
// The command byte that is to be left behind.
static uint8_t firmware_byte;
static int pending_command;
static bool out_full, out_aux;
static uint8_t out;
static struct fifo answers, aux, keyboard, bios;
static uint64_t aux_ready;
// When the byte the keyboard is sending arrives, or 0 while it sends none.
static uint64_t key_arrives;
static size_t keys_at;
static bool aux_argument, streaming;
static uint64_t next_motion;

// Shift pressed beforehand, then Ctrl pressed, Q pressed and released, and
// Ctrl released.
static const uint8_t typed[] = { 0x2a, 0x1d, 0x10, 0x90, 0x9d };

static void push(struct fifo *f, uint8_t b) {
    f->bytes[f->tail++ % sizeof(f->bytes)] = b;
}

static bool empty(const struct fifo *f) {
    return f->head == f->tail;
}

static uint8_t pop(struct fifo *f) {
    return f->bytes[f->head++ % sizeof(f->bytes)];
}

static void put_out(uint8_t b, bool is_aux) {
    out = b;
    out_aux = is_aux;
    out_full = true;
}

static void run_devices(void) {
    if (m.moving && streaming && now >= next_motion) {
        push(&aux, 0x08);
        push(&aux, 1);
        push(&aux, 1);
        next_motion = now + 10000;
    }
    if (!out_full && !empty(&answers)) {
        put_out(pop(&answers), false);
    }
    // A byte begun before the keyboard was disabled still arrives.
    if (key_arrives == 0 && !empty(&keyboard) && !out_full
     && (command_byte & CB_KEYBOARD_OFF) == 0) {
        key_arrives = now + FRAME_TIME;
    }
    if (key_arrives != 0 && now >= key_arrives && !out_full) {
        put_out(pop(&keyboard), false);
        key_arrives = 0;
    }
    if (!out_full && !empty(&aux) && now >= aux_ready && (command_byte & CB_AUX_OFF) == 0) {
        put_out(pop(&aux), true);
        aux_ready = now + FRAME_TIME;
    }
}

static void access(void) {
    if (accesses++ == keys_at) {
        for (size_t i = 1; i < sizeof(typed); i++) {
            push(&keyboard, typed[i]);
        }
        // It was on its way for long enough to arrive just here.
        if (!out_full && key_arrives == 0 && (command_byte & CB_KEYBOARD_OFF) == 0) {
            put_out(pop(&keyboard), false);
        }
    }
    run_devices();
    now++;
}

static uint8_t inb(uint16_t port) {
    access();
    if (port == 0x60) {
        out_full = false;
        return out;
    }
    return 0x14 | (out_full ? 0x01 : 0) | (out_full && out_aux ? 0x20 : 0);
}

static void aux_byte(uint8_t value) {
    if (!m.mouse) {
        return;
    }
    aux_ready = now + ANSWER_TIME;
    push(&aux, 0xfa);
    if (aux_argument) {
        aux_argument = false;
        return;
    }
    switch (value) {
        case 0xe9: {
            push(&aux, streaming ? 0x20 : 0x00);
            push(&aux, 2);
            push(&aux, 100);
            break;
        }
        case 0xf2: {
            push(&aux, 0);
            break;
        }
        case 0xf3: {
            aux_argument = true;
            break;
        }
        case 0xf4: {
            streaming = true;
            break;
        }
        case 0xf5:
        case 0xf6: {
            streaming = false;
            break;
        }
    }
}

static void outb(uint16_t port, uint8_t value) {
    access();
    if (port == 0x60) {
        if (pending_command == 0x60) {
            command_byte = value;
        } else if (pending_command == 0xd4) {
            aux_byte(value);
        } else if (pending_command == 0xd2) {
            put_out(value, false);
        }
        pending_command = -1;
        return;
    }
    pending_command = value;
    switch (value) {
        case 0x20: {
            push(&answers, command_byte);
            break;
        }
        case 0xa8: {
            command_byte &= ~CB_AUX_OFF;
            break;
        }
        case 0xa9: {
            push(&answers, 0x00);
            break;
        }
        case 0xad: {
            command_byte |= m.ignores_gating ? 0 : CB_KEYBOARD_OFF;
            break;
        }
        case 0xae: {
            command_byte &= m.ignores_gating ? 0xff : ~CB_KEYBOARD_OFF;
            break;
        }
    }
}

static void stall(uint64_t us) {
    if (key_arrives == 0 && empty(&keyboard) && empty(&aux) && empty(&answers) && !m.moving) {
        now += us;
        return;
    }
    // Devices go on in the meantime.
    for (size_t i = 0; i < us; i++) {
        run_devices();
        now++;
    }
}

static void rm_int(uint8_t int_no, struct rm_regs *out_regs, struct rm_regs *in_regs) {
    (void)int_no;
    (void)out_regs;
    (void)in_regs;
    run_devices();
    if (out_full && !out_aux && (command_byte & CB_IRQ1) != 0) {
        push(&bios, out);
        out_full = false;
        if (m.bios_gates) {
            command_byte &= ~CB_KEYBOARD_OFF;
            firmware_byte &= ~CB_KEYBOARD_OFF;
        }
    }
    now += 10;
}

static void start(const struct machine *machine, size_t at) {
    m = *machine;
    now = 0;
    accesses = 0;
    command_byte = m.command_byte;
    firmware_byte = m.command_byte;
    pending_command = -1;
    out_full = false;
    memset(&answers, 0, sizeof(struct fifo));
    memset(&aux, 0, sizeof(struct fifo));
    memset(&keyboard, 0, sizeof(struct fifo));
    memset(&bios, 0, sizeof(struct fifo));
    aux_ready = 0;
    key_arrives = m.early_key;
    if (m.early_key != 0) {
        push(&keyboard, typed[0]);
    }
    keys_at = at;
    aux_argument = false;
    streaming = m.moving;
    next_motion = 0;
    mouse_active = false;
    have_saved_command_byte = false;
}

static bool keyboard_restored(void) {
    return ((command_byte ^ firmware_byte) & CB_KEYBOARD_OFF) == 0;
}

static const char *session(void) {
    bool found = mouse_init();
    if (!keyboard_restored()) {
        return "the keyboard not as it was after mouse_init()";
    }
    // Keys typed can pass for the answers of a controller that ignores gating.
    if (found != m.mouse && !m.ignores_gating) {
        return m.mouse ? "the mouse not found" : "a mouse found";
    }
    if (found && !streaming) {
        return "the mouse not reporting";
    }
    // A panic in the menu rewinds its data, and it starts over.
    mouse_active = false;
    if (mouse_init() != m.mouse && !m.ignores_gating) {
        return "the mouse not as before after a rewind";
    }
    if (!keyboard_restored()) {
        return "the keyboard not as it was after a rewind";
    }
    mouse_flush();
    if (!keyboard_restored()) {
        return "the keyboard not as it was after mouse_flush()";
    }
    mouse_deinit();
    if (command_byte != firmware_byte) {
        return "the command byte not restored";
    }
    // A controller that ignores gating loses keys as it must, and a BIOS that
    // has no interrupt for them takes none.
    if (m.ignores_gating || (command_byte & CB_IRQ1) == 0) {
        return NULL;
    }
    // The menu waiting for a key, with the keyboard enabled at last.
    command_byte &= ~CB_KEYBOARD_OFF;
    for (size_t i = 0; i < 100; i++) {
        struct rm_regs r = { 0 };
        rm_int(0x16, &r, &r);
        stall(100);
    }
    uint8_t expected[sizeof(typed)];
    size_t count = 0;
    if (m.early_key != 0) {
        expected[count++] = typed[0];
    }
    if (keys_at < accesses) {
        memcpy(expected + count, typed + 1, sizeof(typed) - 1);
        count += sizeof(typed) - 1;
    }
    if (bios.tail != count || memcmp(bios.bytes, expected, count) != 0) {
        return "keys lost, made up, or out of order";
    }
    return NULL;
}

static void run(const char *name, struct machine machine) {
    start(&machine, SIZE_MAX);
    const char *failure = session();
    size_t runs = 1, failures = failure != NULL ? 1 : 0;
    size_t first = 0;
    size_t end = accesses;

    for (size_t at = 0; at < end; at++) {
        start(&machine, at);
        const char *found = session();
        runs++;
        if (found != NULL && failures++ == 0) {
            failure = found;
            first = at;
        }
    }
    printf("K %s=%zu %zu\n", name, runs, failures);
    if (failure != NULL) {
        printf("K %s.first=%s, with keys before access %zu\n", name, failure, first);
    }
}

int main(void) {
    printf("B I8042-SIM\n");
    run("mouse", (struct machine){ .command_byte = 0x47, .mouse = true });
    run("early_key", (struct machine){ .command_byte = 0x47, .mouse = true, .early_key = 1 });
    run(
        "late_key",
        (struct machine){ .command_byte = 0x47, .mouse = true, .early_key = FRAME_TIME }
    );
    run("moving", (struct machine){ .command_byte = 0x47, .mouse = true, .moving = true });
    run("aux_off", (struct machine){ .command_byte = 0x65, .mouse = true });
    run("bios_gates", (struct machine){ .command_byte = 0x47, .mouse = true, .bios_gates = true });
    run("no_mouse", (struct machine){ .command_byte = 0x47 });
    run("off", (struct machine){ .command_byte = 0x57, .mouse = true });
    run("off_early_key", (struct machine){ .command_byte = 0x57, .mouse = true, .early_key = 1 });
    run(
        "off_late_key",
        (struct machine){ .command_byte = 0x57, .mouse = true, .early_key = FRAME_TIME }
    );
    struct machine off_bios_gates = {
        .command_byte = 0x57, .mouse = true, .early_key = FRAME_TIME, .bios_gates = true
    };
    run("off_bios_gates", off_bios_gates);
    run("off_no_irq", (struct machine){ .command_byte = 0x56, .mouse = true, .early_key = 1 });
    run("off_no_mouse", (struct machine){ .command_byte = 0x57 });
    run(
        "ignores_gating",
        (struct machine){ .command_byte = 0x47, .mouse = true, .ignores_gating = true }
    );
    run(
        "off_ignores_gating",
        (struct machine){ .command_byte = 0x57, .mouse = true, .ignores_gating = true }
    );
    printf("E DONE\n");
    return 0;
}
