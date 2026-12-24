#ifndef DRIVERS_H
#define DRIVERS_H
#include "kstd.h"

void mouse_init(void);
void mouse_set_absolute(int x, int y, int buttons);
void uhci_init(void);
void kbd_scancode(uint8_t sc);
void xhci_init(void);
void xhci_poll(void);
int  xhci_present(void);
void mouse_add_relative(int dx, int dy, int buttons);
void mouse_add_wheel(int n);
void uhci_poll(void);
int  uhci_present(void);
int  mouse_x(void);
int  mouse_y(void);
int  mouse_left(void);
int  mouse_pop_click(int *x, int *y);
int  mouse_right(void);
int  mouse_middle(void);
int  mouse_moved_count(void);
int  mouse_wheel_pop(void);
/* once a tablet is bound the absolute stream is authoritative: PS/2 deltas
   would otherwise be applied on top of it and the pointer would jitter */
void mouse_use_absolute(int on);      /* accumulated wheel clicks since last call */
int  mouse_wheel_capable(void);  /* 1 when the device reports a 4th byte  */
int  mouse_click_pop(int *x, int *y);   /* legacy alias of mouse_pop_click */

/* ---- key events ------------------------------------------------------- *
 * Text apps keep using kbd_pop_char(). The desktop needs more than ASCII:
 * modifiers, arrows, function keys and release edges (Cmd+Tab needs to know
 * when the modifier comes back up). One queue carries both.
 */
#define KEV_NONE      0xFFFFu
#define KEV_CHAR(c)   ((uint16_t)((c) & 0xFF))
#define KEV_KEY       0x100u
#define K_SHIFT       0x8000u
#define K_CTRL        0x4000u
#define K_ALT         0x2000u
#define K_GUI         0x1000u       /* the "windows" key stands in for Cmd  */
#define K_MODS        0xF000u
#define K_CODE        0x0FFFu
/* key codes must stay inside 12 bits so the modifier nibble never collides */
#define K_UP          0x0F01u
#define K_DOWN        0x0F02u
#define K_LEFT        0x0F03u
#define K_RIGHT       0x0F04u
#define K_ESC         0x0F05u
#define K_ENTER       0x0F06u
#define K_BACKSPACE   0x0F07u
#define K_TAB         0x0F08u
#define K_DEL         0x0F09u
#define K_HOME        0x0F0Au
#define K_END         0x0F0Bu
#define K_PGUP        0x0F0Cu
#define K_PGDN        0x0F0Du
#define K_INSERT      0x0F0Eu
#define K_SPACE       0x0F0Fu
#define K_F(n)        (uint16_t)(0x0F20u + (n))
#define K_RELEASE     0x0F80u       /* modifier came back up: code = mod mask */

int  kbd_has_char(void);
uint16_t kbd_pop_event(void);
int  kbd_any_event(void);
int  kbd_pop_char(void);
void kbd_flush(void);

#endif

int vgpu_init(void);
int vgpu_active(void);
uint32_t *vgpu_framebuffer(void);
int vgpu_width(void);
int vgpu_height(void);
void vgpu_present(void);
