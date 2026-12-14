// Parts for tests/power/emulator.py, in place of the emulator's own: a battery gauge that follows the datasheet of the MAX17335 (write
// protection, permission to charge for 1.4 s, ship mode), and the PMU with the interrupt of the power key and a way to switch off.
// They write what happens to battery.log in the run's folder, with the virtual time in ms.
using System;
using System.IO;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.CPU;
using Antmicro.Renode.Peripherals.I2C;
using Antmicro.Renode.Peripherals.Memory;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;
using Antmicro.Renode.Peripherals.Miscellaneous;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public static class Diary
    {
        public static double Now(IMachine machine)
        {
            if(machine.SystemBus.TryGetCurrentCPU(out var cpu)) cpu.SyncTime();
            return (double)machine.ClockSource.CurrentValue.TotalNanoseconds / 1e6;
        }
        public static void Write(IMachine machine, string text)
        {
            lock(file) File.AppendAllText(Path.Combine(Environment.GetEnvironmentVariable("RAYNEO_RUN"), "battery.log"),
                FormattableString.Invariant($"{Now(machine):F1} {text}\n"));
        }
        private static readonly object file = new object();
    }

    public class PmuWithKey : BesInternalSpi, IDoubleWordPeripheral
    {
        public PmuWithKey(IMachine machine) : base(machine) { this.machine = machine; }
        public GPIO IRQ { get; } = new GPIO();
        public int KeyReads { get; private set; }
        public bool SwitchesOff { get; set; } = true;

        public void Key(bool down)
        {
            Diary.Write(machine, down ? "key down" : "key up");
            held = down;
            events |= (ushort)(down ? 0x400 : 0x800);
            Update();
        }
        public void Event(uint bits)                    // something that is not the key, e.g. 0x8 = calendar
        {
            events |= (ushort)bits;
            IRQ.Set(events != 0);
        }
        public new void WriteDoubleWord(long offset, uint value)
        {
            base.WriteDoubleWord(offset, value);
            if(offset == 8) answer = -1;                // also for the other chips on this bus, whose answer comes from the base model
            if(offset != 8 || ((base.ReadDoubleWord(4) >> 7) & 15) != 0) return;
            int register = (int)((value >> 18) & 0x3ff);
            bool read = (value & (1u << 28)) != 0;
            ushort data = (ushort)(value >> 2);
            if(register == 0x5e && read) { KeyReads++; answer = events | (held ? 0x200 : 0); }
            else if(register == 0x5e) { events &= (ushort)~data; Update(); }
            else if(register == 0x44 && !read) { enabled = data & 0x18; Update(); }
            else if(register == 0x4f && !read && (data & 1) != 0)
            {
                if(++offWrites == 1) Diary.Write(machine, "pmu off");
                if(SwitchesOff) foreach(var cpu in machine.SystemBus.GetCPUs()) cpu.IsHalted = true;
                else if(offWrites == 100) Diary.Write(machine, "pmu off, 100 times");
            }
        }
        public new uint ReadDoubleWord(long offset)
        {
            uint value = base.ReadDoubleWord(offset);
            return offset == 8 && answer >= 0 ? (uint)answer << 2 : value;
        }
        private void Update()
        {
            bool wanted = ((events & 0x400) != 0 && (enabled & 8) != 0) || ((events & 0x800) != 0 && (enabled & 0x10) != 0) || (events & 0xf3ff) != 0;
            IRQ.Set(wanted);
        }
        private readonly IMachine machine;
        private ushort events;
        private bool held;
        private int enabled, offWrites, answer = -1;
    }
}

namespace Antmicro.Renode.Peripherals.I2C
{
    public class Max17335 : II2CPeripheral
    {
        public Max17335(IMachine machine, bool right = false) { this.machine = machine; name = right ? "right" : "left"; Reset(); }

        // A reset of the processor does not reach the gauge: only the model's own start sets these.
        public void Reset()
        {
            if(started) return;
            started = true;
            word[0x0b] = 0x7007;
            word[0x61] = 0x00f9;
            word[0x28] = 0x0bb8;
            word[0x2a] = 0xe100;
            Cell(82, 4000, 25);
        }
        public void Cell(int percent, int millivolts, int celsius)
        {
            word[0x06] = (ushort)(percent << 8);
            word[0x1a] = (ushort)(millivolts * 64 / 5);
            word[0x1b] = (ushort)(short)(celsius << 8);
        }
        public void Set(int register, uint value) { word[register] = (ushort)value; }
        public void Mark(string text) { Diary.Write(machine, text); }

        // For traffic.py: sees the writes to the registers 0x04 (target) and 0x10 (commands) of the I2C controller, writes down whole transfers.
        public void Tap(uint offset, uint value)
        {
            if(offset == 4) { target = value & 0x7f; return; }
            if((value & 0x100) != 0) reads++;
            else transfer += FormattableString.Invariant($" {value & 0xff:x2}");
            if((value & 0x200) == 0) return;
            Diary.Write(machine, FormattableString.Invariant($"i2c {target:x2}{transfer}") + (reads > 0 ? " r" + reads : ""));
            transfer = "";
            reads = 0;
        }

        public void Write(byte[] bytes)
        {
            if(bytes.Length == 0) return;
            if(shipped) Diary.Write(machine, name + " traffic after ship mode");
            cursor = bytes[0];
            high = false;
            if(bytes.Length == 1) return;
            ushort value = (ushort)(bytes[1] | (bytes.Length > 2 ? bytes[2] << 8 : 0));
            bool again = cursor == 0x61 && last == 0x61 && word61 == value, locked = (word[0x61] & 1) != 0;
            string what = bytes.Length == 3 ? "write" : "BAD LENGTH write";
            if(cursor == 0x61)
            {
                word61 = value;
                if(again) word[0x61] = value;
            }
            else if(locked) what = "REFUSED write";
            else if(cursor == 0x00) { if((value & 0x20) == 0) fed = Diary.Now(machine); }
            else if(cursor == 0x0b) { word[0x0b] = value; shipped |= (value & 0x80) != 0; }
            else if((word[0x0b] & 0x8000) != 0 || (cursor != 0x28 && cursor != 0x2a)) word[cursor] = value;
            else what = "IGNORED write";      // the chip sets these two itself outside manual charging
            last = cursor;
            Diary.Write(machine, FormattableString.Invariant($"{name} {what} {cursor:x2}={value:x4}"));
        }
        public byte[] Read(int count = 1)
        {
            if(cursor == 0x1a && !high) Diary.Write(machine, name + " read");       // the voltage: once in each reading of ours
            var result = new byte[count];
            for(int i = 0; i < count; i++)
            {
                ushort value = (cursor == 0x1c || cursor == 0x1d) ? (ushort)(Diary.Now(machine) - fed < 1400 ? word[0x28] : (ushort)(0x10000 - 640)) : word[cursor];
                result[i] = (byte)(high ? value >> 8 : value);
                if(high) cursor = (cursor + 1) & 255;
                high = !high;
            }
            last = -1;
            return result;
        }
        public void FinishTransmission() { }

        private readonly IMachine machine;
        private readonly string name;
        private readonly ushort[] word = new ushort[256];
        private int cursor, last = -1;
        private ushort word61;
        private double fed = -10000;
        private bool high, shipped, started;
        private uint target;
        private int reads;
        private string transfer = "";
    }

}

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // PSRAM controller with its state in 0x404 bits 16..19 (hal_psram_sleep 0x10ae04): 4 running, 2 power-down. The emulator's own
    // controller always says 0. A read of PSRAM while it is down is written to the diary: on the chip it would not answer.
    public class PsramWithSleep : IDoubleWordPeripheral, IKnownSize
    {
        public PsramWithSleep(IMachine machine, MappedMemory storage) { this.machine = machine; inner = new BesPsram(storage); }
        public long Size => inner.Size;
        public bool Down => state == 2;
        public int Downs { get; private set; }
        public void Reset() { inner.Reset(); state = 4; }
        public uint ReadDoubleWord(long offset)
        {
            uint value = inner.ReadDoubleWord(offset);
            return offset == 0x404 ? (value & ~0xf0000u) | state << 16 : value;
        }
        public void WriteDoubleWord(long offset, uint value)
        {
            inner.WriteDoubleWord(offset, value);
            if(offset == 4 && value == 0x10) { state = 2; Downs++; }
            else if(offset == 0x24) state = 4;
        }
        private readonly IMachine machine;
        private readonly BesPsram inner;
        private uint state = 4;
    }

    // Deep sleep as the program can see it on the chip: with SLEEPDEEP set, a WFI ends only for a line in the four wake masks of the
    // clock unit (0x40000084, 0x88, 0x1d4, 0x21c; hal_cmu_lpu_sleep 0x12e588), and the 6 MHz counter stands still meanwhile. Lines that
    // are enabled but not in the masks are switched off in the NVIC for that time, so they stay pending and come after the wake-up.
    // Writes "deep sleep", "woken by NN" and "deep sleep without a wake-up line" to the diary.
    public class DeepSleep : IDoubleWordPeripheral, IKnownSize
    {
        public DeepSleep(IMachine machine, BesClockUnit clocks)
        {
            this.machine = machine;
            this.clocks = clocks;
        }
        public long Size => 0x10;
        public int Sleeps { get; private set; }
        public SleepWatchdog Watchdog { get; set; }         // with WatchdogStops: the case the first glasses test is to tell apart
        public bool WatchdogStops { get; set; }
        public int IgnoreLine { get; set; } = -1;           // a line that wakes nothing although it is in the masks: "neither" of the test
        public void Attach(ICPU cpu) { ((TranslationCPU)cpu).AddHookAtWfiStateChange(Changed); }
        public uint ReadDoubleWord(long offset) => offset == 0 ? (uint)Sleeps : 0;
        public void WriteDoubleWord(long offset, uint value) { }
        public void Reset() { }

        private void Changed(bool entering)
        {
            var bus = machine.SystemBus;
            if(entering)
            {
                if((bus.ReadDoubleWord(0xE000ED10) & 4) == 0) return;
                bool any = false;
                for(int i = 0; i < 4; i++)
                {
                    uint mask = bus.ReadDoubleWord(0x40000000u + Masks[i]);
                    if(IgnoreLine >= 0 && IgnoreLine / 32 == i) mask &= ~(1u << (IgnoreLine % 32));
                    uint on = bus.ReadDoubleWord(0xE000E100u + 4u * (uint)i);
                    gated[i] = on & ~mask;
                    any |= (on & mask) != 0;
                    if(gated[i] != 0) bus.WriteDoubleWord(0xE000E180u + 4u * (uint)i, gated[i]);
                }
                deep = true;
                Sleeps++;
                clocks.Pause(true);
                if(WatchdogStops && Watchdog != null) Watchdog.Hold(true);
                Diary.Write(machine, any ? "deep sleep" : "deep sleep without a wake-up line");
            }
            else if(deep)
            {
                deep = false;
                clocks.Pause(false);
                if(WatchdogStops && Watchdog != null) Watchdog.Hold(false);
                string lines = "";
                for(int i = 0; i < 4; i++)
                {
                    uint pending = bus.ReadDoubleWord(0xE000E200u + 4u * (uint)i) & ~gated[i];
                    for(int bit = 0; bit < 32; bit++) if((pending >> bit & 1) != 0) lines += FormattableString.Invariant($" {32 * i + bit}");
                    if(gated[i] != 0) bus.WriteDoubleWord(0xE000E100u + 4u * (uint)i, gated[i]);
                    gated[i] = 0;
                }
                Diary.Write(machine, "woken by" + (lines == "" ? " nothing pending" : lines));
            }
        }
        private static readonly uint[] Masks = { 0x84, 0x88, 0x1d4, 0x21c };
        private readonly IMachine machine;
        private readonly BesClockUnit clocks;
        private readonly uint[] gated = new uint[4];
        private bool deep;
    }

    // The watchdog (Arm SP805, 16384 Hz), as ../../../RayNeo-emulator/platform-recovery/BesWatchdog.cs, writing to this diary. It counts on
    // in deep sleep: what the first test on the glasses is to show. Second expiry with the interrupt pending: the processor stops.
    public class SleepWatchdog : IDoubleWordPeripheral, IKnownSize
    {
        public SleepWatchdog(IMachine machine)
        {
            this.machine = machine;
            timer = new LimitTimer(machine.ClockSource, 16384, this, "wdt", direction: Direction.Descending, limit: uint.MaxValue, eventEnabled: true,
                autoUpdate: true);
            timer.LimitReached += Expire;
            Reset();
        }
        public GPIO IRQ { get; } = new GPIO();
        public long Size => 0x1000;
        public void Reset() { timer.Reset(); load = uint.MaxValue; control = 0; pending = false; locked = false; IRQ.Unset(); }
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
                    control = value & 3; timer.Enabled = !held && (control & 1) != 0;
                    break;
                case 0xc: pending = false; IRQ.Unset(); Reload(); break;
            }
        }
        public void Hold(bool held) { this.held = held; timer.Enabled = !held && (control & 1) != 0; }
        private bool held;
        private void Reload() { timer.Limit = load == 0 ? 1 : load; timer.ResetValue(); }
        private void Expire()
        {
            if(pending && (control & 2) != 0)
            {
                Diary.Write(machine, "watchdog second expiry: reset");
                foreach(var cpu in machine.SystemBus.GetCPUs()) if(cpu is BaseCPU core) core.IsHalted = true;
                timer.Enabled = false;                  // the chip starts again: nothing more of this run
                return;
            }
            Diary.Write(machine, "watchdog first expiry");
            pending = true; IRQ.Set((control & 1) != 0);
        }
        private readonly IMachine machine;
        private readonly LimitTimer timer;
        private uint load, control;
        private bool pending, locked;
    }
}
