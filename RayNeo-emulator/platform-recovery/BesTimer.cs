using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // One BES SP804 channel. In one-shot mode the counter stops at zero,
    // even while the control register still reads enabled. The HAL polls
    // VALUE from the IRQ handler before acknowledging the interrupt.
    public class BesTimer : IDoubleWordPeripheral, IKnownSize
    {
        public BesTimer(IMachine machine, ulong frequency)
        {
            this.machine = machine;
            timer = new LimitTimer(machine.ClockSource, frequency, this, "counter",
                direction: Direction.Descending, limit: 0x100000000, eventEnabled: true, autoUpdate: true);
            timer.LimitReached += Expire;
            Reset();
        }
        public GPIO IRQ { get; } = new GPIO();
        public long Size => 0x20;
        public void Reset()
        {
            timer.Reset(); load = uint.MaxValue; control = 0x20;
            pending = expired = false; IRQ.Unset();
        }
        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0: case 0x18: return load;
                case 4:
                    if(machine.SystemBus.TryGetCurrentCPU(out var cpu)) cpu.SyncTime();
                    ulong ticks = timer.Value;
                    return expired || ticks == 0 ? 0u : (uint)System.Math.Min(uint.MaxValue, ticks - 1);
                case 8: return control;
                case 0x10: return pending ? 1u : 0u;
                case 0x14: return pending && (control & 0x20) != 0 ? 1u : 0u;
                default: return 0;
            }
        }
        public void WriteDoubleWord(long offset, uint value)
        {
            if(machine.SystemBus.TryGetCurrentCPU(out var cpu)) cpu.SyncTime();
            switch(offset)
            {
                case 0:
                    load = value; expired = false;
                    Reload();
                    timer.Enabled = (control & 0x80) != 0;
                    break;
                case 8:
                    bool starting = (value & 0x80) != 0 && (control & 0x80) == 0;
                    control = value;
                    timer.Divider = (value & 0xc) == 4 ? 16u : (value & 0xc) == 8 ? 256u : 1u;
                    if(starting && expired) { Reload(); expired = false; }
                    timer.Enabled = !expired && (value & 0x80) != 0;
                    break;
                case 0xc: pending = false; break;
                case 0x18: load = value; break;
            }
            IRQ.Set(pending && (control & 0x20) != 0);
        }
        private void Reload()
        {
            // LOAD is latched on the next timer clock edge. Count the loaded
            // value through zero before asserting the one-shot interrupt.
            // Without the latch cycle the AP occasionally sees AON one tick
            // short of its deadline in hwtimer's ISR and abandons the queue.
            timer.Limit = (ulong)load + 1 + ((control & 1) != 0 ? 1ul : 0ul);
            timer.Value = timer.Limit;
        }
        private void Expire()
        {
            pending = true;
            if((control & 1) != 0) { expired = true; timer.Enabled = false; }
            else timer.Limit = (control & 0x40) != 0 ? (ulong)load + 1 : (control & 2) != 0 ? 0x100000000ul : 0x10000ul;
            IRQ.Set((control & 0x20) != 0);
        }
        private readonly IMachine machine;
        private readonly LimitTimer timer;
        private uint load, control;
        private bool pending, expired;
    }
}
