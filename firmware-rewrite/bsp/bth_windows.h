/* BTH 1.0.4.12 windows as seen from the AP. All upper bounds are exclusive.
 * Stock study Part 8 §§1, 3 and Part 9b. */
#ifndef BSP_BTH_WINDOWS_H
#define BSP_BTH_WINDOWS_H

#define BTH_RAM_FIRST       0x23000000
#define BTH_RAM_END         0x231a0000
#define BTH_NOR_FIRST       0x28000000
#define BTH_NOR_END         0x28400000
#define BTH_NOR_CONTROLLER  0x50140000
#define BTH_NOR_CTRL_END    0x50148000

#define BTH_IPC_POINTERS    0x230dffe0
#define BTH_IPC_RING1       0x23c024e8
#define BTH_IPC_TX_LIST     0x23c0676c
#define BTH_IPC_CONTROL     0x23c06808

#endif
