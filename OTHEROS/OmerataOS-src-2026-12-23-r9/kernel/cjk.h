#ifndef CJK_H
#define CJK_H
#include "kstd.h"

/* Bitmap CJK face: 16x16 cells, 4 bits of alpha per pixel (16 grey levels),
   generated offline from a real outline font with supersampled downscale.
   The table lives on the ext4 volume as /system/cjk.dat so the kernel image
   stays inside its 864 KiB load window.

   A second atlas, /system/cjk32.dat, carries 32x32 cells for the characters
   that appear in window titles and pane headings, so large text keeps the
   same soft edges as the outlines it was rendered from. */

int            cjk_init(void);          /* 0 on success, -1 when the file is missing */
int            cjk_ready(void);
const uint8_t *cjk_glyph(int code);     /* 128 bytes of 4bpp rows, or 0 */
int            cjk_count(void);

int            cjk32_init(void);        /* optional; UI heading atlas        */
int            cjk32_ready(void);
const uint8_t *cjk32_glyph(int code);   /* 512 bytes of 4bpp rows, or 0      */
int            cjk32_count(void);

#endif
