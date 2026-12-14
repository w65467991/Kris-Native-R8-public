/* Instantiate the reviewed BES transport for tunnel 1, with its own rings and rptun worker. */
#if BSP_BTH
#define BTH_LINK_INSTANCE 1
#include "dsp_link.c"
#endif
