/* Fixed HiFi4 windows. Ends are exclusive. Stock study Part 1 §§1–2. */
#ifndef BSP_DSP_WINDOWS_H
#define BSP_DSP_WINDOWS_H

#define DSP_PSRAM_ALIAS       0x20000000
#define DSP_LIB_FIRST        0x1b600000
#define DSP_LIB_END          0x1b700000
#define DSP_LIB_UNCACHED     (DSP_LIB_FIRST + DSP_PSRAM_ALIAS)
#define DSP_LIB_UP_OFFSET    0x50000
#define DSP_IMAGE_FIRST      0x1bc00000
#define DSP_IMAGE_END        0x1c000000
#define DSP_IMAGE_UNCACHED   (DSP_IMAGE_FIRST + DSP_PSRAM_ALIAS)
#define DSP_IMAGE_SIZE       (DSP_IMAGE_END - DSP_IMAGE_FIRST)
#define DSP_IMAGE_NOR        0x30e10000
/* NOR is 16 MiB (BOOT-AND-ROLLBACK.md 1.1: the last partition ends at offset 0x1000000). The stock's dsp_open copies
 * 0x400000 bytes from 0x30e10000, so its last 0x210000 bytes are read past the end of the chip: what the bus gives
 * there is not known (Part 1, open item 5), and a fault would end a trial. We read to the end of NOR only and
 * clear the rest of the window: the file is 1,461,920 bytes, what follows is the DSP's own data and heap. */
#define DSP_NOR_END          0x31000000
#define DSP_IMAGE_NOR_SIZE   (DSP_NOR_END - DSP_IMAGE_NOR)
#define DSP_SCRIPT_NOR       0x30fd0000

#define DSP_IRAM_FIRST       0x00880000
#define DSP_IRAM_END         0x00900000
#define DSP_DRAM_FIRST       0x20880000
#define DSP_DRAM_END         0x20900000
#define DSP_BUS_DRAM_FIRST   0x20a80000
#define DSP_BUS_DRAM_END     0x20b00000
#define DSP_CONTROL_FIRST    0x20afffa0
#define DSP_CONTROL_SIZE     8
#define DSP_TUNNEL_FIRST     0x23c00000
#define DSP_TUNNEL_END       0x23c00330
#define DSP_TUNNEL_SLOT_SIZE 0x110
#define DSP_TUNNEL_SLOT      (DSP_TUNNEL_FIRST + 2 * DSP_TUNNEL_SLOT_SIZE)
#define DSP_TUNNEL_RSC       (DSP_TUNNEL_SLOT + 0x40)
#define DSP_TUNNEL_RSC_SIZE  (DSP_TUNNEL_SLOT_SIZE - 0x40)
#define DSP_ICS_FIRST        0x23c1d000
#define DSP_ICS_SIZE         0x1000

/* Where the recorder FIFO is expected: the HiFi4's PSRAM, named by its uncached alias (a cached reply is mapped onto
 * it). smf.json declares the arec2 FIFO cacheable (cacheable=#1), and the HiFi4 reaches only PSRAM through its cache: its
 * IRAM and DRAM are local memories (addr_remap_cpu_to_dev_internal, Part 1 §1). The HiFi4's PSRAM is the window the AP
 * stages its image in. LIKELY, not PROVEN: Part 2 §5 leaves the stock heap's address UNKNOWN. So dsp_fifo_ram also takes
 * a reply in the DSP's local DRAM below the channel pointer pair: a trial is not spent on that inference. Everything else
 * is refused and logged with its address. The link's fixed memory lies outside by construction (asserted in dsp_link.c);
 * ring 0 and the DSP's channel, which the DSP places itself, are excluded as they are accepted (dsp_link.c). */
#define DSP_FIFO_FIRST       DSP_IMAGE_UNCACHED
#define DSP_FIFO_END         (DSP_IMAGE_END + DSP_PSRAM_ALIAS)

/* D2's smf_pool and dsp_up_mode have linker backing in .psram.dsp.
 * Both are accessed through the uncached alias. smf_pool replaces the
 * stock AP pool at 0x39d3ace0 and supplies stable GET and allocator
 * transaction storage. dsp_up_mode replaces 0x39d85544 (opOther0).
 * The licence SET scratch goes inline. The recorder FIFO itself is
 * acquired by name from HiFi4 and accepted only by dsp_fifo_ram.
 */
#define DSP_SMF_POOL_SIZE    0x5000
#ifdef DSP_HOST
#define DSP_PSRAM_DATA
#else
#define DSP_PSRAM_DATA       __attribute__((section(".psram.dsp"), aligned(64)))
#endif

#define DSP_GUARD_SIZE       32
#define DSP_AP_PSRAM_END     (DSP_LIB_FIRST - DSP_GUARD_SIZE)

#endif
