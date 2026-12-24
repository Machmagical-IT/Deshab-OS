#include "kstd.h"
#include "irq.h"
#include "drivers.h"

static const char map_lo[128] = {
    0, 0, '1','2','3','4','5','6','7','8','9','0','-','=', 0, 0,
    'q','w','e','r','t','y','u','i','o','p','[',']', 0, 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
    'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' ',
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};
static const char map_hi[128] = {
    0, 0, '!','@','#','$','%','^','&','*','(',')','_','+', 0, 0,
    'Q','W','E','R','T','Y','U','I','O','P','{','}', 0, 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
    'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' ',
};

#define KBD_BUF 128
static volatile uint16_t evbuf[KBD_BUF];
static volatile uint32_t head = 0, tail = 0;
static int shift_down = 0, caps_lock = 0, ctrl_down = 0, alt_down = 0, gui_down = 0;
static int extended = 0;

static void push_ev(uint16_t ev)
{
    uint32_t next = (head + 1) % KBD_BUF;
    if (next != tail) { evbuf[head] = ev; head = next; }
}

static uint16_t mods(void)
{
    return (uint16_t)((shift_down ? K_SHIFT : 0) | (ctrl_down ? K_CTRL : 0) |
                      (alt_down   ? K_ALT   : 0) | (gui_down   ? K_GUI  : 0));
}

static void push_char(char c)
{
    if (c < 0x20) { push_ev((uint16_t)c); return; }
    push_ev((uint16_t)(KEV_CHAR(c) | mods()));
}

static void push_key(uint16_t code) { push_ev((uint16_t)(code | mods())); }

/* E0-prefixed keys. Releases carry bit 0x80 and only the modifiers matter:
   Cmd+Tab has to know when the chord is let go. */
static void push_ext(uint8_t sc)
{
    int rel = (sc & 0x80) != 0;
    uint8_t k = (uint8_t)(sc & 0x7F);
    if (rel) {
        if (k == 0x1D) push_ev(K_CTRL | K_RELEASE);
        else if (k == 0x38) push_ev(K_ALT | K_RELEASE);
        else if (k == 0x5B) push_ev(K_GUI | K_RELEASE);
        return;
    }
    switch (k) {
    case 0x48: push_key(K_UP);     break;
    case 0x50: push_key(K_DOWN);   break;
    case 0x4B: push_key(K_LEFT);   break;
    case 0x4D: push_key(K_RIGHT);  break;
    case 0x47: push_key(K_HOME);   break;
    case 0x4F: push_key(K_END);    break;
    case 0x49: push_key(K_PGUP);   break;
    case 0x51: push_key(K_PGDN);   break;
    case 0x52: push_key(K_INSERT); break;
    case 0x53: push_key(K_DEL);    break;
    case 0x1C: push_key(K_ENTER);     break;
    case 0x0E: push_key(K_BACKSPACE); break;
    default: break;
    }
}

/* set-1 scancode consumer, shared by the 8042 IRQ and the USB HID path:
   a USB keyboard only reports usage bitmaps, but translating them back to
   scancodes keeps one code path for caps, ctrl chords and the E0 prefix. */
void kbd_scancode(uint8_t sc)
{
    if (sc == 0xE0) { extended = 1; return; }
    if (extended) { extended = 0; push_ext(sc); return; }

    if (sc == 0x2A || sc == 0x36) { shift_down = 1; return; }
    if (sc == 0xAA || sc == 0xB6) { shift_down = 0; push_ev(K_SHIFT | K_RELEASE); return; }
    if (sc == 0x3A) { caps_lock = !caps_lock; return; }
    if (sc == 0x3C) { push_ev(KEV_CHAR(0x8E)); return; }   /* F2: Chinese input toggle */
    if (sc >= 0x3B && sc <= 0x44) { push_key(K_F(sc - 0x3B + 1)); return; }
    if (sc == 0x57) { push_key(K_F(11)); return; }
    if (sc == 0x58) { push_key(K_F(12)); return; }
    if (sc == 0x1D) { ctrl_down = 1; return; }
    if (sc == 0x9D) { ctrl_down = 0; push_ev(K_CTRL | K_RELEASE); return; }
    if (sc == 0x38) { alt_down = 1; return; }
    if (sc == 0xB8) { alt_down = 0; push_ev(K_ALT | K_RELEASE); return; }
    if (sc == 0x5B) { gui_down = 1; return; }
    if (sc == 0xDB) { gui_down = 0; push_ev(K_GUI | K_RELEASE); return; }
    if (sc & 0x80) return;

    /* editing / navigation keys become key codes so chords see them */
    if (sc == 0x1C) { push_key(K_ENTER); return; }
    if (sc == 0x0E) { push_key(K_BACKSPACE); return; }
    if (sc == 0x0F) { push_key(K_TAB); return; }
    if (sc == 0x39) { push_key(K_SPACE); return; }
    if (sc == 0x01) { push_key(K_ESC); return; }

    char c = shift_down ? map_hi[sc] : map_lo[sc];
    if (!c) return;
    if (ctrl_down && c >= 'a' && c <= 'z') { push_ev((uint16_t)((c - 'a' + 1) | mods())); return; }
    if (ctrl_down && c >= 'A' && c <= 'Z') { push_ev((uint16_t)((c - 'A' + 1) | mods())); return; }
    if (caps_lock && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    else if (caps_lock && c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    push_char(c);
}

int kbd_has_char(void) { return head != tail; }

/* Text consumers only get printable characters and the classic control codes
   (\n, \b, ctrl-A..Z); arrows and modifiers are taken by the desktop. */
int kbd_pop_char(void)
{
    while (head != tail) {
        uint16_t ev = evbuf[tail];
        tail = (tail + 1) % KBD_BUF;
        uint16_t code = (uint16_t)(ev & 0x0FFF);
        if (code && code < 0x100) return (int)code;
    }
    return -1;
}

uint16_t kbd_pop_event(void)
{
    if (head == tail) return KEV_NONE;
    uint16_t ev = evbuf[tail];
    tail = (tail + 1) % KBD_BUF;
    return ev;
}

int kbd_any_event(void) { return head != tail; }

void kbd_flush(void) { tail = head; }

void kbd_irq(void)
{
    uint8_t status = inb(0x64);
    if (!(status & 0x01)) return;
    uint8_t sc = inb(0x60);
    if (status & 0x20) return;          /* AUX byte, belongs to the mouse */
    kbd_scancode(sc);
}
