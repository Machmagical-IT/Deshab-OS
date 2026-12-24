#ifndef THEME_H
#define THEME_H

/* OmerataOS -- light theme: white / black with blue controls */
#define TH_TEXT        0x1C1C1E
#define TH_TEXT_DIM    0x5A5A60
#define TH_MUTED       0x8A8A8E
#define TH_ACCENT      0x0A84FF
#define TH_ACCENT_DARK 0x0060DF
#define TH_WHITE       0xFFFFFF
#define TH_WIN_BG      0xFFFFFF
#define TH_WIN_BORDER  0xD5DBE5
#define TH_TITLE_TOP   0xFCFDFF
#define TH_TITLE_BOT   0xEDF1F7
#define TH_BG_TOP      0xF7F9FC
#define TH_BG_BOT      0xDCE4F0
#define TH_DOCK_BG     0xFFFFFF
#define TH_OK          0x2FB344
#define TH_WARN        0xFF9500
#define TH_ERR         0xFF3B30
#define TH_SHADOW      0x000000

/* short aliases used across the UI code */
#define C_WHITE        TH_WHITE
#define C_TEXT         TH_TEXT
#define C_TEXT_DIM     TH_TEXT_DIM
#define C_TEXT_FAINT   0x9A9AA2
#define C_MUTED        TH_MUTED
/* the accent is a runtime value so Settings can recollect the whole UI */
extern uint32_t ui_accent, ui_accent_dark, ui_accent_pale;
#define C_ACCENT       ui_accent
#define C_ACCENT_DARK  ui_accent_dark
#define C_ACCENT_PALE  ui_accent_pale
#define C_ERR          TH_ERR
#define C_WARN         TH_WARN
#define C_OK           TH_OK
#define C_BLACK        0x0A0A0C

#endif
