using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.CPU;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // MCU and always-on CMUs. Only clock/reset latches, the system timebase
    // and read-to-acquire semaphores are modeled. Other words retain writes.
    public class BesClockUnit : IDoubleWordPeripheral, IKnownSize, INumberedGPIOOutput
    {
        public BesClockUnit(IMachine machine, bool alwaysOn, bool bthSide = false)
        {
            this.machine = machine;
            this.alwaysOn = alwaysOn;
            this.bthSide = bthSide;
            for(int i = 0; i < 8; i++) irqLines.Add(i, new GPIO());
            firstLock = alwaysOn ? 0x100 : 0xc0;
            lockCount = alwaysOn ? 16 : 8;
            counter = alwaysOn ? 0x50 : bthSide ? 0x90 : 0x288;
            pairs = new HashSet<long>(alwaysOn
                ? new long[] { 0x10, 0x40, 0xc8, 0x180, 0x190 }
                // 0x60/0x64: the system and flash clock selection, set and clear, both read back as the state (hal_cmu_sys_set_freq; the glasses
                // read cmu60 = cmu64 = 0081e702 in trial 213).
                : new long[] { 0, 8, 0x10, 0x34, 0x3c, 0x44, 0x60, 0xe4, 0x160, 0x170, 0x178, 0x188, 0x244, 0x254 });
            Reset();
        }

        public long Size => 0x1000;
        public CortexM Bth { get; set; }
        public CortexM Apc1 { get; set; }
        public BesClockUnit MailboxPeer { get; set; }
        public IReadOnlyDictionary<int, IGPIO> Connections => irqLines;

        // Cortex-M PPB uses its privileged system map independently of the MPU
        // regions. Stock Renode 1.17.1 faults on a privileged VTOR read after
        // this firmware enables its first eight regions (MMFAR=0xe000ed08).
        // Represent only that implicit window in an unused BTH MPU slot.
        public void MapBthPrivatePeripheralBus()
        {
            const uint rnr = 0xe000ed98, rbar = rnr + 4, rlar = rnr + 8;
            var bus = machine.SystemBus;
            uint saved = bus.ReadDoubleWord(rnr, Bth);
            bus.WriteDoubleWord(rnr, 15, Bth);
            if((bus.ReadDoubleWord(rlar, Bth) & 1) == 0)
            {
                bus.WriteDoubleWord(rbar, 0xe0000001, Bth); // privileged RW, XN
                bus.WriteDoubleWord(rlar, 0xe00fffe7, Bth); // device memory (MAIR index 3)
            }
            bus.WriteDoubleWord(rnr, saved, Bth);
        }

        public void Reset()
        {
            Array.Clear(words, 0, words.Length);
            freeLocks = (1u << lockCount) - 1;
            indications = irqMask = 0;
            lock(polls) polls.Clear();
            UpdateMailbox();
        }

        public uint ReadDoubleWord(long offset)
        {
            if(MailboxPeer != null)
            {
                if(offset == IndSet || offset == IndSet + 4) return indications;
                if(offset == MaskSet || offset == MaskSet + 4) return irqMask;
                if(offset == RxStatus) return RawAndMasked(MailboxPeer.indications >> 16, irqMask);
                if(offset == TxStatus) return RawAndMasked(indications, irqMask >> 16);
            }
            if(offset >= firstLock && offset < firstLock + lockCount * 4)
            {
                uint mask = 1u << (int)((offset - firstLock) / 4);
                bool acquired = (freeLocks & mask) != 0;
                freeLocks &= ~mask;
                return acquired ? 1u : 0u;
            }
            if(offset == firstLock + lockCount * 4) return freeLocks;
            if(offset == counter || offset == counter + 4)
            {
                bool onCpu = machine.SystemBus.TryGetCurrentCPU(out var cpu);
                if(onCpu) cpu.SyncTime();
                // The AON timebase and slow timer compare share a source.
                // A CPU's elapsed time can be ahead of the peripheral clock at
                // a multi-core synchronization point (notably during key debounce).
                ulong ns = machine.ClockSource.CurrentValue.TotalNanoseconds;
                if(onCpu && offset == counter && cpu is BaseCPU core) FastForwardPolling(core, ns);
                if(!alwaysOn) ns -= pausedNs + (pausedSince.HasValue ? ns - pausedSince.Value : 0);
                ulong hz = alwaysOn ? 16000ul : 6000000ul;
                ulong ticks = ns / 1000000000 * hz + ns % 1000000000 * hz / 1000000000;
                return offset == counter ? (uint)ticks : (uint)(ticks >> 32);
            }
            if(!alwaysOn && !bthSide && offset == 0x8c)
            {
                // Low-power-unit clock switch: bit 5 requests it, bit 7 reports
                // it ready. hal_sleep_proc skips WFI while the request is pending.
                // Only the AP's light sleep is modeled; APC1's power-down
                // handshake is not, so that core keeps its busy idle loop.
                uint value = words[offset / 4];
                bool apc1 = Apc1 != null && machine.SystemBus.TryGetCurrentCPU(out var reader) && reader == Apc1;
                return (value & 0x20) != 0 && !apc1 ? value | 0x80 : value;
            }
            if(!alwaysOn && offset == 0x1ac)
            {
                uint request = words[0x1a0 / 4];
                return (request & 0x01ffffff) | ((request & 0xfe000000) << 1);
            }
            return words[(pairs.Contains(offset - 4) ? offset - 4 : offset) / 4];
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(MailboxPeer != null && WriteMailbox(offset, value)) return;
            if(alwaysOn && offset == 0xcc && (value & 0x200) != 0) Release(Bth, words[0xb8 / 4] & ~127u);
            if(alwaysOn && offset == 0x1a4 && (words[offset / 4] & 2) != 0 && (value & 2) == 0)
                Release(Apc1, words[0xb4 / 4] & ~127u);
            if(offset >= firstLock && offset < firstLock + lockCount * 4)
            {
                if((value & 1) != 0) freeLocks |= 1u << (int)((offset - firstLock) / 4);
            }
            else if(pairs.Contains(offset)) words[offset / 4] |= value;
            else if(pairs.Contains(offset - 4)) words[(offset - 4) / 4] &= ~value;
            else words[offset / 4] = value;
        }

        // Busy-wait delays (hal_sys_timer_delay*, up_udelay, up_mdelay) read
        // the counter every few instructions, and each read must synchronize
        // the CPU's time, which costs far more host time than the guest loop.
        // Once a CPU has polled tightly for a while, let it skip ahead by a
        // fraction of the time it has already spent polling. The loop still
        // sees a monotonic counter and exits at its first read past the
        // deadline: at most 1/16 of the elapsed wait, and never more than
        // MaxSkipMicroseconds, late. Interrupts wait for the skip to end.
        private void FastForwardPolling(BaseCPU core, ulong ns)
        {
            lock(polls)
            {
                if(!polls.TryGetValue(core, out var poll)) polls[core] = poll = new PollState();
                ulong gap = TightPollInstructions * 1000ul / Math.Max(1u, core.PerformanceInMips);
                if(ns >= poll.Next && ns - poll.Next <= gap) poll.Count++;
                else { poll.Count = 0; poll.Start = ns; }
                poll.Next = ns;
                if(poll.Count < MinimumPolls) return;
                ulong skip = Math.Min(MaxSkipMicroseconds, (ns - poll.Start) / 16000);
                if(skip == 0) return;
                core.SkipTime(TimeInterval.FromMicroseconds(skip));
                poll.Next = ns + skip * 1000;
            }
        }

        private class PollState { public ulong Start, Next; public int Count; }
        private readonly Dictionary<BaseCPU, PollState> polls = new Dictionary<BaseCPU, PollState>();
        private const ulong TightPollInstructions = 64;
        private const int MinimumPolls = 32;
        private const ulong MaxSkipMicroseconds = 50;

        private long IndSet => bthSide ? 0x134 : 0x98;
        private long MaskSet => bthSide ? 0x168 : 0x1f4;
        private long RxStatus => bthSide ? 0x174 : 0xec;
        private long TxStatus => bthSide ? 0x170 : 0x224;
        private static uint RawAndMasked(uint value, uint mask) => (value & 15) | ((value & mask & 15) << 16);

        private bool WriteMailbox(long offset, uint value)
        {
            if(offset == IndSet) indications |= value;
            else if(offset == IndSet + 4)
            {
                uint accepted = ((indications & value) >> 16) & 15;
                indications = (indications | accepted) & ~value;
            }
            else if(offset == MaskSet) irqMask |= value;
            else if(offset == MaskSet + 4) irqMask &= ~value;
            else return false;
            UpdateMailbox();
            MailboxPeer.UpdateMailbox();
            return true;
        }

        private void UpdateMailbox()
        {
            uint incoming = ((MailboxPeer?.indications ?? 0) >> 16) & irqMask;
            uint completed = indications & (irqMask >> 16);
            for(int i = 0; i < 4; i++)
            {
                irqLines[i].Set((incoming & (1u << i)) != 0);
                irqLines[4 + i].Set((completed & (1u << i)) != 0);
            }
        }

        private void Release(CortexM core, uint table)
        {
            if(core == null || !core.IsHalted || table == 0) return;
            uint sp = machine.SystemBus.ReadDoubleWord(table, core);
            uint entry = machine.SystemBus.ReadDoubleWord(table + 4, core);
            if((entry & 1) == 0 || sp == 0) return;
            core.VectorTableOffset = table;
            core.SP = sp; core.PC = entry; core.IsHalted = false;
            this.Log(LogLevel.Info, "Released core at PC 0x{0:X8}, SP 0x{1:X8}", entry, sp);
        }

        // Deep sleep (firmware-rewrite/tests/power/Battery.cs, DeepSleep): the fast counter stands still while the clocks are off.
        // Nobody else calls it; the slow counter of the always-on unit runs on.
        public void Pause(bool paused)
        {
            ulong now = machine.ClockSource.CurrentValue.TotalNanoseconds;
            if(paused && !pausedSince.HasValue) pausedSince = now;
            else if(!paused && pausedSince.HasValue) { pausedNs += now - pausedSince.Value; pausedSince = null; }
        }
        private ulong pausedNs;
        private ulong? pausedSince;

        private readonly IMachine machine;
        private readonly bool alwaysOn;
        private readonly bool bthSide;
        private readonly Dictionary<int, IGPIO> irqLines = new Dictionary<int, IGPIO>();
        private uint indications, irqMask;
        private readonly int firstLock, lockCount, counter;
        private readonly HashSet<long> pairs;
        private readonly uint[] words = new uint[0x1000 / 4];
        private uint freeLocks;
    }
}
