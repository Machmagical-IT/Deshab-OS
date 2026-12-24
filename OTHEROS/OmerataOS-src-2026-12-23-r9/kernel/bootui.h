#ifndef BOOTUI_H
#define BOOTUI_H
#include "kstd.h"

void bootui_begin(int total_steps);
void bootui_step(const char *msg, int progress);
void bootui_status(const char *msg);
void bootui_done(void);

#endif
