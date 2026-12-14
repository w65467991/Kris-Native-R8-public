#ifndef BSP_DSP_PORT_H
#define BSP_DSP_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef DSP_HOST
void *dsp_memory(uintptr_t address);
uint32_t dsp_read(uint32_t address);
void dsp_write(uint32_t address, uint32_t value);
uint8_t dsp_read_byte(uint32_t address);
void dsp_write_byte(uint32_t address, uint8_t value);
unsigned dsp_lock(void);
void dsp_unlock(unsigned flags);
void dsp_barrier(void);
void dsp_irq_disable(unsigned line);
void dsp_irq_detach(unsigned line);
void dsp_irq_bind(unsigned line, void (*handler)(void));
void dsp_irq_mask(unsigned line);
void dsp_irq_disarm(unsigned line);
#if BSP_DSP_TRIAL
bool dsp_irq_pending(unsigned line);
#endif
int dsp_priority(int priority);
void dsp_priority_restore(int had);
#else
#include <sched.h>
#include <nuttx/arch.h>
#include <nuttx/irq.h>

#define dsp_memory(address) ((void *)(uintptr_t)(address))
static inline uint32_t dsp_read(uint32_t address)
{
    return *(volatile uint32_t *)dsp_memory(address);
}
static inline void dsp_write(uint32_t address, uint32_t value)
{
    *(volatile uint32_t *)dsp_memory(address) = value;
}
static inline uint8_t dsp_read_byte(uint32_t address)
{
    return *(volatile uint8_t *)dsp_memory(address);
}
static inline void dsp_write_byte(uint32_t address, uint8_t value)
{
    *(volatile uint8_t *)dsp_memory(address) = value;
}
static inline irqstate_t dsp_lock(void) { return enter_critical_section(); }
static inline void dsp_unlock(irqstate_t flags) { leave_critical_section(flags); }
static inline void dsp_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void dsp_irq_disable(unsigned line)
{
    up_disable_irq(16 + line);
    dsp_write(0xe000e280 + (line / 32) * 4, 1u << (line % 32));
}
static inline void dsp_irq_detach(unsigned line)
{
    dsp_irq_disable(line);
    irq_detach(16 + line);
}

static inline int dsp_irq_dispatch(int irq, void *context, void *arg)
{
    (void)irq;
    (void)context;
    ((void (*)(void))arg)();
    return 0;
}

static inline void dsp_irq_bind(unsigned line, void (*handler)(void))
{
    irq_attach(16 + line, dsp_irq_dispatch, (void *)handler);
}

/* up_disable_irq includes the stock DSB and ISB. */
static inline void dsp_irq_mask(unsigned line) { up_disable_irq(16 + line); }
static inline void dsp_irq_disarm(unsigned line) { irq_detach(16 + line); }
#if BSP_DSP_TRIAL
static inline bool dsp_irq_pending(unsigned line)
{
    return (dsp_read(0xe000e200 + (line / 32) * 4) & (1u << (line % 32))) != 0;
}
#endif

/* Lowers the calling thread to at most `priority`; returns what it had, for dsp_priority_restore. Never raises. */
static inline int dsp_priority(int priority)
{
    struct sched_param param;
    if (sched_getparam(0, &param)) return -1;
    int had = param.sched_priority;
    if (had > priority) {
        param.sched_priority = priority;
        sched_setparam(0, &param);
    }
    return had;
}

static inline void dsp_priority_restore(int had)
{
    struct sched_param param;
    if (had < 0 || sched_getparam(0, &param) || param.sched_priority >= had) return;
    param.sched_priority = had;
    sched_setparam(0, &param);
}
#endif

/* hal_cmu_hifi4_{sleep,wakeup}_irq_register, in stock store order. */
static inline void dsp_irq_arm(unsigned line, void (*handler)(void))
{
    dsp_irq_bind(line, handler);
    dsp_write_byte(0xe000e400 + line, 0xa0);
    dsp_write(0xe000e280 + (line / 32) * 4, 1u << (line % 32));
    dsp_write(0xe000e100 + (line / 32) * 4, 1u << (line % 32));
}

#endif
