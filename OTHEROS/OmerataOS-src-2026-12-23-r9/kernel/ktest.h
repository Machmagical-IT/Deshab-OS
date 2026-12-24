#ifndef KTEST_H
#define KTEST_H
#include "kstd.h"

/* A short in-kernel smoke suite: every subsystem that the desktop depends on
   gets one cheap, side-effect-free probe.  The shell renders the result. */
typedef struct {
    char name[32];
    int  ok;
    char detail[72];
} ktest_item_t;

int ktest_run(ktest_item_t *items, int max);

#endif
