using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // ARM SP805 (DDI 0270B): LOAD 0x0, VALUE 0x4, CONTROL 0x8 (bit 0 interrupt and count enable,
    // bit 1 reset enable), INTCLR 0xC, LOCK 0xC00 (0x1ACCE551 unlocks). First expiry: interrupt and
    // reload. Second expiry with the interrupt still pending and RESEN set: reset. The stock driver
    // uses exactly these words (recovery 1.0.7.22: _wdt_load 0x10082a5c, hal_wdt_start 0x10082a90).
    public class BesWatchdog : IDoubleWordPeripheral, IKnownSize
    {
        public BesWatchdog(IMachine machine, ulong frequency = 16384)
        {
            this.machine = machine;
            timer = new LimitTimer(machine.ClockSource, frequency, this, "wdt", direction: Direction.Descending,
                limit: uint.MaxValue, eventEnabled: true, autoUpdate: true);
            timer.LimitReached += Expire;
            Reset();
        }
        public GPIO IRQ { get; } = new GPIO();
        public long Size => 0x1000;
        public void Reset()
        {
            timer.Reset(); load = uint.MaxValue; control = 0; pending = false; locked = false; IRQ.Unset();
        }
        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0: return load;
                case 4: return (uint)timer.Value;
                case 8: return control;
                case 0x10: return pending ? 1u : 0;
                case 0x14: return pending && (control & 1) != 0 ? 1u : 0;
                case 0xc00: return locked ? 1u : 0;
                default: return 0;
            }
        }
        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 0xc00) { locked = value != 0x1acce551; return; }
            if(locked) return;
            switch(offset)
            {
                case 0: load = value; Reload(); break;
                case 8:
                    if((value & 1) != 0 && (control & 1) == 0) Reload();
                    if(control != value) BoardPower.Log(machine, $"watchdog control {value} load {load / 16.384:F0} ms");
                    control = value & 3; timer.Enabled = (control & 1) != 0;
                    break;
                case 0xc: pending = false; IRQ.Unset(); Reload(); break;
            }
        }
        private void Reload() { timer.Limit = load == 0 ? 1 : load; timer.ResetValue(); }
        private void Expire()
        {
            if(pending && (control & 2) != 0) { BoardPower.Stop(machine, "reset:watchdog"); return; }
            BoardPower.Log(machine, "watchdog first expiry");
            pending = true; IRQ.Set((control & 1) != 0);
        }
        private readonly IMachine machine;
        private readonly LimitTimer timer;
        private uint load, control;
        private bool pending, locked;
    }
}
