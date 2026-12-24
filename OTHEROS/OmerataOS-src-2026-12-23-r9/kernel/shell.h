#ifndef SHELL_H
#define SHELL_H
#include "kstd.h"

void shell_init(void);
void shell_key(char c);
void shell_auto(const char *line);
void shell_render(int x, int y, int w, int h);
int  shell_cur_line(void);
int  shell_cur_col(void);
void shell_print_banner(void);

#endif
