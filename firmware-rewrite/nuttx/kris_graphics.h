#ifndef KRIS_GRAPHICS_H
#define KRIS_GRAPHICS_H
#include <stdbool.h>
#include <stdint.h>

void kg_clear(void);
void kg_box(int x, int y, int w, int h, int radius, unsigned level, bool fill);
void kg_line(int x, int y, int end_x, int end_y, unsigned level);
void kg_text(int x, int y, int width, int size, unsigned level, const char *text);
int kg_width(int size, const char *text);
void kg_digits(int x, int y, int height, unsigned level, const char *text);
void kg_icon(int index, int cx, int cy, unsigned level);
void kg_mascot(int x, int y, unsigned level, bool step);
#endif
