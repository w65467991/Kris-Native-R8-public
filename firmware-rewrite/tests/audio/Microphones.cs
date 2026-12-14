using System;
using System.Collections.Generic;
using System.IO;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;
using Antmicro.Renode.Peripherals.Timers;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // The part of the audio codec that bsp/audio.c uses, for emulator.py: registers that keep what is written, and, while the
    // bits are set that the stock sets last, 16 samples of five channels every millisecond (or another number, see Pace) into the channel of DMA0 that reads
    // 0x5030001c. The sound comes from a file (16 bit, five channels, again from the start at its end).
    // MADE UP: that these bits are enough, that power, clocks, supply and microphones are there, the rate, the order of the channels.
    public class Microphones : IDoubleWordPeripheral, IKnownSize
    {
        public Microphones(IMachine machine)
        {
            bus = machine.SystemBus;
            clock = new LimitTimer(machine.ClockSource, 1000, this, "samples", limit: 1, direction: Direction.Ascending,
                                   workMode: WorkMode.Periodic, enabled: false, eventEnabled: true);
            clock.LimitReached += Tick;
            Reset();
        }

        public long Size => 0x5000;
        public uint SilentStart { get; set; }                   // the how many-th switching on falls silent after two seconds; 0 = none
        public void Pace(uint start, uint samples) { paces[start] = samples; }      // samples a second for the how many-th switching on; otherwise 16000
        public uint Starts { get; private set; }
        public uint Delivered { get; private set; }             // milliseconds since it was switched on

        public void Load(string path)
        {
            byte[] data = File.ReadAllBytes(path);
            sound = new ushort[data.Length / 2];
            Buffer.BlockCopy(data, 0, sound, 0, sound.Length * 2);
        }

        public void Reset()
        {
            Array.Clear(words, 0, words.Length);
            clock.Enabled = false;
            Delivered = Starts = 0;
            at = 0;
        }

        public uint ReadDoubleWord(long offset) => words[offset / 4];

        public void WriteDoubleWord(long offset, uint value)
        {
            words[offset / 4] = value;
            bool runs = (words[0] & 0x803) == 0x803 && (words[0x80 / 4] & 0x3f) == 0x3f && (words[0xc4 / 4] & 1) != 0;
            if(runs == clock.Enabled) return;
            this.Log(LogLevel.Info, runs ? "microphones on" : "microphones off");
            if(runs) { Starts++; Delivered = owed = 0; }
            clock.Enabled = runs;
        }

        private void Tick()
        {
            if(sound.Length == 0 || (Starts == SilentStart && Delivered >= 2000)) return;
            for(uint channel = 0; channel < 8; channel++)
            {
                uint regs = Dma + 0x100 + 0x20 * channel, config = bus.ReadDoubleWord(regs + 0x10), line = config >> 1 & 31;
                if((config & 1) == 0 || bus.ReadDoubleWord(regs) != 0x5030001c) continue;
                if(line != 8 || (bus.ReadDoubleWord(0x40000270) >> 18 & 0x3f) != 0) continue;     // the only line looked at
                uint samples;
                owed += paces.TryGetValue(Starts, out samples) ? samples : 16000;
                uint count = owed / 1000 * 5;
                owed %= 1000;
                for(uint i = 0; i < count; i++)
                {
                    uint to = bus.ReadDoubleWord(regs + 4), control = bus.ReadDoubleWord(regs + 12);
                    bus.WriteWord(to, sound[at]);
                    at = (at + 1) % sound.Length;
                    bus.WriteDoubleWord(regs + 4, to + 2);
                    bus.WriteDoubleWord(regs + 12, --control);
                    if((control & 0xfff) != 0) continue;
                    uint next = bus.ReadDoubleWord(regs + 8) & ~3u;
                    if(next == 0) { clock.Enabled = false; return; }
                    for(uint word = 0; word < 4; word++) bus.WriteDoubleWord(regs + 4 * word, bus.ReadDoubleWord(next + 4 * word));
                }
                Delivered++;
                return;
            }
        }

        private const uint Dma = 0x401a0000;
        private readonly IBusController bus;
        private readonly LimitTimer clock;
        private readonly uint[] words = new uint[0x5000 / 4];
        private ushort[] sound = new ushort[0];
        private readonly Dictionary<uint, uint> paces = new Dictionary<uint, uint>();
        private uint owed;                                      // thousandths of a sample
        private int at;
    }
}
