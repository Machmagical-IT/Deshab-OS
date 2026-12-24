#include "kstd.h"
#include "irq.h"
#include "drivers.h"

static int mx = 512, my = 384;
static int mleft = 0, mright = 0, mmiddle = 0;
static volatile int moved = 0;

/* click edge queue: the GUI loop can be busy repainting for longer than a
   quick click lasts, so presses are latched here instead of sampled. */
#define CLICK_Q 8
static volatile int click_x[CLICK_Q], click_y[CLICK_Q];
static volatile uint32_t click_head = 0, click_tail = 0;
static uint8_t packet[4];
static int state = 0;
static int psize = 3;            /* 4 once the wheel is negotiated        */
static volatile int wheel = 0;   /* accumulated wheel clicks              */
static int wheel_ok = 0;
static int abs_pointer = 0;

#define SCREEN_W 1024
#define SCREEN_H 768

/* The 8042 status bits are not implemented on every emulator. Waiting on them
   without a bound is exactly what froze the phone-side builds right after the
   clock was read: mouse_init() is the first thing that touches port 0x64.
   Bounded waits turn a missing controller into "no PS/2, keep booting". */
#define WAIT_SPIN 2000000u

static int wait_write(void)
{
    for (uint32_t n = 0; n < WAIT_SPIN; n++)
        if (!(inb(0x64) & 0x02)) return 1;
    /* some firmwares keep IBF latched; writing anyway is safer than dying */
    return 1;
}

static int wait_read(void)
{
    for (uint32_t n = 0; n < WAIT_SPIN; n++)
        if (inb(0x64) & 0x01) return 1;
    return 0;
}

/* 0xF2 answers with an ACK byte followed by the device id, so the shared
   mouse_write() (which returns the ACK) can never see it. Read both. */
static int mouse_id_query(void)
{
    if (!wait_write()) return -1;
    outb(0x64, 0xD4);
    if (!wait_write()) return -1;
    outb(0x60, 0xF2);
    if (!wait_read()) return -1;
    (void)inb(0x60);            /* ACK */
    if (!wait_read()) return -1;
    return (int)inb(0x60);      /* 0 plain, 3 wheel, 4 five-button */
}

static int last_id = -1;

static int mouse_write(uint8_t v)
{
    if (!wait_write()) return 0;
    outb(0x64, 0xD4);
    if (!wait_write()) return 0;
    outb(0x60, v);
    if (!wait_read()) return 0;
    last_id = inb(0x60);
    return 1;
}

void mouse_init(void)
{
    /* keep IRQ1 from stealing the AUX ACK bytes while we hand-shake */
    __asm__ volatile ("cli");
    /* drain stale bytes left by firmware before talking to the controller */
    for (uint32_t n = 0; n < 64 && (inb(0x64) & 0x01); n++) (void)inb(0x60);

    if (!wait_write()) goto dead;
    outb(0x64, 0xA8);

    if (!wait_write()) goto dead;
    outb(0x64, 0x20);
    if (!wait_read()) goto dead;
    uint8_t cfg = inb(0x60);
    cfg |= 0x03;                 /* keyboard IRQ1 + AUX IRQ12 */
    cfg &= (uint8_t)~0x20;
    if (!wait_write()) goto dead;
    outb(0x64, 0x60);
    if (!wait_write()) goto dead;
    outb(0x60, cfg);

    /* IntelliMouse handshake: the sample-rate dance is the only way a PS/2
       pointer reveals a fourth packet byte, which is where the wheel lives. */
    if (mouse_write(0xF3) && mouse_write(200) &&
        mouse_write(0xF3) && mouse_write(100) &&
        mouse_write(0xF3) && mouse_write(80)) {
        int id = mouse_id_query();
        /* the magic switches the device into 4-byte reports; if we ignore
           that the parser stays one byte behind and buttons never register */
        if (id == 3 || id == 4) { psize = 4; wheel_ok = 1; }
        else {
            /* no wheel: put the rate back and keep 3-byte parsing */
            mouse_write(0xF3); mouse_write(100);
        }
    }
    if (!mouse_write(0xF6)) goto dead;
    if (!mouse_write(0xF4)) goto dead;
    /* the ID query can leave its answer behind; a single stale byte shifts
       every following packet and the pointer goes deaf to buttons */
    for (uint32_t n = 0; n < 64 && (inb(0x64) & 0x01); n++) (void)inb(0x60);
    state = 0;
    klog("mouse: PS/2 enabled%s", wheel_ok ? ", wheel" : "");
    __asm__ volatile ("sti");
    return;

dead:
    state = 0;
    __asm__ volatile ("sti");
    klog("mouse: 8042 timeout, no PS/2 (pointer stays on uhci/tablet path)");
}

void mouse_irq(void)
{
    uint8_t status = inb(0x64);
    if (!(status & 0x01)) return;
    uint8_t data = inb(0x60);
    if (!(status & 0x20)) return;

    if (state == 0 && !(data & 0x08)) return;
    packet[state++] = data;
    if (state < psize) return;
    state = 0;
    if (psize == 4) {
        /* the 4th byte is a signed 4-bit counter: 8..15 are negative */
        uint8_t z = packet[3] & 0x0F;
        wheel += (z & 0x08) ? (int)z - 16 : (int)z;
    }

    uint8_t flags = packet[0];
    if (flags & 0xC0) return;

    int dx = (int)packet[1] - ((flags & 0x10) ? 256 : 0);
    int dy = (int)packet[2] - ((flags & 0x20) ? 256 : 0);
    if (!abs_pointer) {
        mx += dx;
        my -= dy;
    }
    if (mx < 0) mx = 0;
    if (my < 0) my = 0;
    if (mx > SCREEN_W - 1) mx = SCREEN_W - 1;
    if (my > SCREEN_H - 1) my = SCREEN_H - 1;

    int was_left = mleft;
    mleft   = (flags & 0x01) ? 1 : 0;
    if (mleft && !was_left) {
        uint32_t next = (click_head + 1) % CLICK_Q;
        if (next != click_tail) {
            click_x[click_head] = mx;
            click_y[click_head] = my;
            click_head = next;
        }
    }
    mright  = (flags & 0x02) ? 1 : 0;
    mmiddle = (flags & 0x04) ? 1 : 0;
    moved++;
}

void mouse_use_absolute(int on) { abs_pointer = on; }

void mouse_set_absolute(int x, int y, int buttons)
{
    abs_pointer = 1;
    int nx = x * (SCREEN_W - 1) / 32767;
    int ny = y * (SCREEN_H - 1) / 32767;
    if (nx < 0) nx = 0; if (nx >= SCREEN_W) nx = SCREEN_W - 1;
    if (ny < 0) ny = 0; if (ny >= SCREEN_H) ny = SCREEN_H - 1;
    if (nx == mx && ny == my && buttons == mleft) return;
    mx = nx; my = ny;
    int was_left = mleft;
    mleft = buttons & 1;
    if (mleft && !was_left) {
        uint32_t next = (click_head + 1) % CLICK_Q;
        if (next != click_tail) {
            click_x[click_head] = mx; click_y[click_head] = my; click_head = next;
        }
    }
    mright = (buttons & 2) ? 1 : 0;
    mmiddle = (buttons & 4) ? 1 : 0;
    moved++;
}

int mouse_x(void) { return mx; }
int mouse_y(void) { return my; }
int mouse_left(void) { return mleft; }
int mouse_right(void) { return mright; }
int mouse_middle(void) { return mmiddle; }
int mouse_moved_count(void) { return moved; }

void mouse_add_wheel(int n) { wheel += n; wheel_ok = 1; }

/* boot-protocol mice report deltas, not an absolute position */
void mouse_add_relative(int dx, int dy, int buttons)
{
    if (abs_pointer) return;         /* an absolute device owns the cursor */
    int nx = mx + dx, ny = my + dy;
    if (nx < 0) nx = 0; if (nx >= SCREEN_W) nx = SCREEN_W - 1;
    if (ny < 0) ny = 0; if (ny >= SCREEN_H) ny = SCREEN_H - 1;
    if (nx == mx && ny == my && buttons == mleft) return;
    mx = nx; my = ny;
    int was_left = mleft;
    mleft = buttons & 1;
    if (mleft && !was_left) {
        uint32_t next = (click_head + 1) % CLICK_Q;
        if (next != click_tail) {
            click_x[click_head] = mx; click_y[click_head] = my; click_head = next;
        }
    }
    mright = (buttons & 2) ? 1 : 0;
    mmiddle = (buttons & 4) ? 1 : 0;
    moved++;
}

int mouse_wheel_pop(void)
{
    int w = wheel;
    wheel = 0;
    return w;
}

int mouse_wheel_capable(void) { return wheel_ok; }
int mouse_click_pop(int *x, int *y) { return mouse_pop_click(x, y); }

int mouse_pop_click(int *x, int *y)
{
    if (click_tail == click_head) return 0;
    if (x) *x = click_x[click_tail];
    if (y) *y = click_y[click_tail];
    click_tail = (click_tail + 1) % CLICK_Q;
    return 1;
}
