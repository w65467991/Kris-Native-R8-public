#include "rayneo_release.h"
#ifdef RAYNEO_KRIS_LENS
.section .rodata.kris_fonts,"a",%progbits
.balign 4
.global kris_text_font
kris_text_font:
.incbin "kris_text.bin"
.global kris_digit_font
kris_digit_font:
.incbin "kris_digits.bin"
.global kris_tile_icons
kris_tile_icons:
.incbin "kris_icons.bin"
#endif
