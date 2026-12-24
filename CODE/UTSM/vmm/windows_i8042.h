/* Pollable i8042 keyboard + PS/2 AUX mouse controller for the Windows guest.
 * No host input enters these queues until the compositor explicitly assigns
 * guest focus (kern.guest.windows.key / .mouse). */
#ifndef WINDOWS_I8042_H
#define WINDOWS_I8042_H
struct win_i8042 {
    unsigned char fifo[16], head, count, mode, pending, output, leds, scan_set;
    unsigned short aux_mask;   /* bit i: fifo slot i came from the AUX port */
    unsigned char aux_cmd;     /* 1 = next 0x60 write goes to the AUX device */
    unsigned char aux_pending; /* AUX command awaiting its argument byte */
    unsigned char aux_enable;  /* 1 = streaming (0xF4) */
};
static void wk_push(struct win_i8042 *k, unsigned char b) {
    if (k->count < sizeof(k->fifo)) {
        unsigned idx = (k->head + k->count) & 15;
        k->fifo[idx] = b;
        k->aux_mask &= (unsigned short)~(1u << idx);
        k->count++;
    }
}
static void wk_push_aux(struct win_i8042 *k, unsigned char b) {
    if (k->count < sizeof(k->fifo)) {
        unsigned idx = (k->head + k->count) & 15;
        k->fifo[idx] = b;
        k->aux_mask |= (unsigned short)(1u << idx);
        k->count++;
    }
}
static int wk_head_is_aux(struct win_i8042 *k) {
    return k->count && (k->aux_mask & (1u << k->head));
}
static void wk_init(struct win_i8042 *k) {
    *k = (struct win_i8042){ .mode = 0x30, .output = 3, .scan_set = 2 };
}
static unsigned char wk_in(struct win_i8042 *k, unsigned port) {
    if (port == 0x64)
        return (unsigned char)(4 | (k->count != 0) |
                               (wk_head_is_aux(k) ? 0x20 : 0));
    if (!k->count) return 0;
    unsigned char b = k->fifo[k->head];
    unsigned idx = k->head;
    k->head = (k->head + 1) & 15;
    k->aux_mask &= (unsigned short)~(1u << idx);
    --k->count;
    return b;
}
/* AUX (mouse) command byte handling. Mirrors a generic PS/2 mouse. */
static void wk_aux_out(struct win_i8042 *k, unsigned char v) {
    if (k->aux_pending) {
        unsigned char cmd = k->aux_pending;
        k->aux_pending = 0;
        switch (cmd) {
        case 0xf3: case 0xe8: wk_push_aux(k, 0xfa); return;         /* sample rate / resolution */
        case 0xe6: case 0xe7: wk_push_aux(k, 0xfa); return;         /* scaling */
        case 0xeb: case 0xea: wk_push_aux(k, 0xfa); return;         /* wrap / stream mode */
        }
        wk_push_aux(k, 0xfa);
        return;
    }
    switch (v) {
    case 0xff: /* reset */
        k->aux_enable = 0;
        wk_push_aux(k, 0xfa); wk_push_aux(k, 0xaa); wk_push_aux(k, 0x00);
        break;
    case 0xf6: /* set defaults */
        wk_push_aux(k, 0xfa);
        break;
    case 0xf4: /* enable reporting */
        k->aux_enable = 1;
        wk_push_aux(k, 0xfa);
        break;
    case 0xf5: /* disable reporting */
        k->aux_enable = 0;
        wk_push_aux(k, 0xfa);
        break;
    case 0xf2: /* get device id */
        wk_push_aux(k, 0xfa); wk_push_aux(k, 0x00);
        break;
    case 0xf3: case 0xe8: case 0xe6: case 0xe7:
    case 0xeb: case 0xea:
        k->aux_pending = v;
        wk_push_aux(k, 0xfa);
        break;
    default:
        wk_push_aux(k, 0xfa);
        break;
    }
}
static void wk_out(struct win_i8042 *k, unsigned port, unsigned char v) {
    if (port == 0x64) {
        k->pending = 0;
        switch (v) {
        case 0x20: wk_push(k, k->mode); break;
        case 0x60: case 0xd1: k->pending = v; break;
        case 0xaa: wk_push(k, 0x55); break; /* controller self-test */
        case 0xab: wk_push(k, 0); break;    /* first port present */
        case 0xa9: wk_push(k, 0); break;    /* auxiliary device present */
        case 0xa8: k->mode &= (unsigned char)~0x20; break; /* enable AUX clock */
        case 0xa7: k->mode |= 0x20; break;                 /* disable AUX clock */
        case 0xad: k->mode |= 0x10; break;
        case 0xae: k->mode &= ~0x10; break;
        case 0xd0: wk_push(k, k->output); break;
        case 0xd4: k->aux_cmd = 1; break;
        }
        return;
    }
    if (k->aux_cmd) {
        k->aux_cmd = 0;
        wk_aux_out(k, v);
        return;
    }
    unsigned cmd = k->pending;
    k->pending = 0;
    switch (cmd) {
    case 0x60: k->mode = v; return;
    case 0xd1: k->output = v; return;
    case 0xed: k->leds = v & 7; wk_push(k, 0xfa); return;
    case 0xf0:
        if (v > 3) { wk_push(k, 0xfe); return; }
        wk_push(k, 0xfa);
        if (!v) wk_push(k, k->scan_set); else k->scan_set = v;
        return;
    case 0xf3: wk_push(k, 0xfa); return;
    }
    switch (v) {
    case 0xee: wk_push(k, 0xee); break;
    case 0xff: k->scan_set = 2; k->leds = 0;
               wk_push(k, 0xfa); wk_push(k, 0xaa); break;
    case 0xf2: wk_push(k, 0xfa); wk_push(k, 0xab); wk_push(k, 0x83); break;
    case 0xed: case 0xf0: case 0xf3: k->pending = v; wk_push(k, 0xfa); break;
    case 0xf4: case 0xf5: case 0xf6: wk_push(k, 0xfa); break;
    default: wk_push(k, 0xfe); break;
    }
}
#endif
