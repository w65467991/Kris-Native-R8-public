#ifndef __ARCH_ARM_INCLUDE_CHIP_IRQ_H
#define __ARCH_ARM_INCLUDE_CHIP_IRQ_H

#define BEST1700_LINES     120          /* as in the stock's vector table */
#define BEST1700_IRQ(line) (16 + (line))
#define NR_IRQS            (16 + BEST1700_LINES)

#endif
