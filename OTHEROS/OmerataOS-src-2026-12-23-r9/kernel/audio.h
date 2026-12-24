#ifndef AUDIO_H
#define AUDIO_H
#include "kstd.h"
#include "appapi.h"

int  audio_init(void);
int  audio_present(void);
int  audio_info(os_audio_t *out);
int  audio_open(int rate, int channels);
int  audio_write(const void *pcm, uint32_t bytes);
int  audio_close(void);
int  audio_volume(int volume);
int  audio_position(void);

#endif
