#ifndef PINYIN_H
#define PINYIN_H
#include "kstd.h"

/* /system/pinyin.dat: 8-byte header ("PYI1", u16 syllables, u16 chars),
   then 12 bytes per syllable { char py[9]; u8 count; u16 start; },
   then count u16 codepoints.  Built offline from pypinyin + wordfreq so the
   first candidate is the common reading. */

int pinyin_init(void);
int pinyin_ready(void);
int pinyin_syllables(void);
/* returns the candidate count and points *chars at the u16 array, or 0 */
int pinyin_lookup(const char *syllable, const unsigned short **chars);

#endif
