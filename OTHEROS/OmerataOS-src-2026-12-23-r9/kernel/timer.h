#ifndef TIMER_H
#define TIMER_H
#include "kstd.h"

void     timer_init(void);
uint32_t timer_ticks(void);
uint32_t timer_uptime_ms(void);
uint32_t timer_uptime_s(void);
void     timer_delay_ms(uint32_t ms);
void     timer_sleep_ms(uint32_t ms);
void     time_now(int *h, int *m, int *s);
uint32_t timer_epoch(void);
void     timer_set_timezone(int minutes);
int      timer_timezone(void);
void     date_now(int *d, int *mo, int *y);
void     timer_irq(void);

#endif
