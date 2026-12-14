#ifndef RAYNEO_NUTTX_MENU_H
#define RAYNEO_NUTTX_MENU_H

#include <stdbool.h>

enum { RAYNEO_MENU_COUNT = 3 };

void rayneo_menu_display(unsigned selection, bool detail);
const char *rayneo_menu_title(unsigned selection);

#endif
