using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Memory;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public interface IBesDmaFifoReader
    {
        bool TryReadDma(int width, byte[] buffer, int count);
    }

    // PL080-style BES DMA: memory copies and peripheral TX. With no RX source
    // asserting a request, peripheral-to-memory channels stay armed.
    public class BesDma : IDoubleWordPeripheral, IKnownSize, IGPIOReceiver
    {
        public BesDma(IMachine machine) { this.machine = machine; }
        public GPIO IRQ { get; } = new GPIO();
        public long Size => 0x1000;

        public void Reset()
        {
            Array.Clear(words, 0, words.Length);
            complete = errors = enabled = 0;
            nandReady = false; i2cReceiving = false;
            IRQ.Unset();
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0: return Masked(complete, 15) | Masked(errors, 14);
                case 4: return Masked(complete, 15);
                case 0x0c: return Masked(errors, 14);
                case 0x14: return complete;
                case 0x18: return errors;
                case 0x1c: return enabled;
                default: return words[offset / 4];
            }
        }

        private uint Masked(uint bits, int shift)
        {
            uint mask = 0;
            for(int ch = 0; ch < 8; ch++)
                mask |= ((words[(0x110 + ch * 0x20) / 4] >> shift) & 1) << ch;
            return bits & mask;
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 8) complete &= ~value;
            else if(offset == 0x10) errors &= ~value;
            else
            {
                words[offset / 4] = value;
                if(offset >= 0x110 && offset < 0x200 && (offset - 0x110) % 0x20 == 0)
                {
                    int ch = (int)((offset - 0x110) / 0x20);
                    uint bit = 1u << ch;
                    if((value & 1) == 0) enabled &= ~bit;
                    else
                    {
                        enabled |= bit;
                        uint flow = (value >> 11) & 7;
                        if(flow <= 1 || (flow == 2 && nandReady && IsNandRx(ch))) Transfer(ch);
                        else if(flow == 2) DrainI2c();
                    }
                }
            }
            IRQ.Set(ReadDoubleWord(0) != 0);
        }

        public void OnGPIO(int number, bool value)
        {
            if(number == 5) { if(value) DrainConsole(); return; }
            if(number == 7) return; // synchronous TX starts when the channel is enabled
            if(number == 6) { if(value) DrainI2c(); return; }
            nandReady = value;
            if(!value) return;
            for(int ch = 0; ch < 8; ch++)
                if((enabled & (1u << ch)) != 0 && IsNandRx(ch)) Transfer(ch);
            IRQ.Set(ReadDoubleWord(0) != 0);
        }

        private bool IsNandRx(int ch) => words[(0x100 + ch * 0x20) / 4] == 0x40198008;
        private bool nandReady;
        private bool i2cReceiving;

        private void DrainConsole()
        {
            var bus = machine.SystemBus;
            for(int ch = 0; ch < 8; ch++)
            {
                int reg = (0x100 + ch * 0x20) / 4;
                if((enabled & (1u << ch)) == 0 || words[reg] != 0x4000b000 || (words[reg+4] & 0x3800) != 0x1000) continue;
                while((bus.ReadDoubleWord(0x4000b018) & 0x10) == 0 && (words[reg+3] & 0xfff) != 0)
                {
                    bus.WriteByte(words[reg+1], (byte)bus.ReadDoubleWord(words[reg]));
                    if((words[reg+3] & (1u << 27)) != 0) words[reg+1]++;
                    if((--words[reg+3] & 0xfff) != 0) continue;
                    if((words[reg+3] & 0x80000000) != 0) complete |= 1u << ch;
                    uint next = words[reg+2] & ~3u;
                    if(next == 0) { enabled &= ~(1u << ch); words[reg+4] &= ~1u; break; }
                    for(int i = 0; i < 4; i++) words[reg+i] = bus.ReadDoubleWord(next + (uint)(4*i));
                }
            }
            IRQ.Set(ReadDoubleWord(0) != 0);
        }

        private void DrainI2c()
        {
            if(i2cReceiving) return;
            i2cReceiving = true;
            try
            {
                for(int ch = 0; ch < 8; ch++)
                {
                    int reg = (0x100 + ch * 0x20) / 4;
                    if((enabled & (1u << ch)) == 0 || words[reg] != 0x50007010) continue;
                    uint count = words[reg + 3] & 0xfff;
                    while(count > 0 && machine.SystemBus.ReadDoubleWord(0x50007078) != 0)
                    {
                        byte data = machine.SystemBus.ReadByte(words[reg]);
                        machine.SystemBus.WriteByte(words[reg + 1], data);
                        if((words[reg + 3] & (1u << 27)) != 0) words[reg + 1]++;
                        count--;
                    }
                    words[reg + 3] = (words[reg + 3] & ~0xfffu) | count;
                    if(count != 0) continue;
                    if((words[reg + 3] & 0x80000000) != 0) complete |= 1u << ch;
                    enabled &= ~(1u << ch); words[reg + 4] &= ~1u;
                }
                IRQ.Set(ReadDoubleWord(0) != 0);
            }
            finally { i2cReceiving = false; }
        }

        private void Transfer(int ch)
        {
            int reg = (0x100 + ch * 0x20) / 4;
            uint bit = 1u << ch;
            var visited = new HashSet<uint>();
            while(true)
            {
                uint control = words[reg + 3];
                int sw = 1 << (int)((control >> 18) & 7), dw = 1 << (int)((control >> 21) & 7);
                uint src = words[reg], dst = words[reg + 1];
                // Byte, halfword and word transfers. Report unsupported packing as a channel error.
                if(sw != dw || sw > 4) { errors |= bit; break; }
                int beats = (int)(control & 0xfff);
                int byteCount = beats * sw;
                if(beats >= 8 && TryBurst(control, src, dst, sw, byteCount))
                {
                    if((control & (1u << 26)) != 0) src += (uint)byteCount;
                    dst += (uint)byteCount;
                }
                else for(int i = 0; i < beats; i++)
                {
                    switch(sw)
                    {
                        case 1: machine.SystemBus.WriteByte(dst, machine.SystemBus.ReadByte(src)); break;
                        case 2: machine.SystemBus.WriteWord(dst, machine.SystemBus.ReadWord(src)); break;
                        case 4: machine.SystemBus.WriteDoubleWord(dst, machine.SystemBus.ReadDoubleWord(src)); break;
                    }
                    if((control & (1u << 26)) != 0) src += (uint)sw;
                    if((control & (1u << 27)) != 0) dst += (uint)dw;
                }
                words[reg] = src;
                words[reg + 1] = dst;
                words[reg + 3] &= ~0xfffu;
                if((control & 0x80000000) != 0) complete |= bit;
                uint next = words[reg + 2] & ~3u;
                if(next == 0) break;
                if(!visited.Add(next) || visited.Count > 1024) { errors |= bit; break; }
                for(int i = 0; i < 4; i++) words[reg + i] = machine.SystemBus.ReadDoubleWord(next + (uint)(4 * i));
            }
            enabled &= ~bit;
            words[reg + 4] &= ~1u;
        }

        // Keep FIFO and overlapping-copy semantics on the beat-wise path.
        // Font reads and flash -> RAM copies can complete one descriptor at a time.
        private bool TryBurst(uint control, uint src, uint dst, int width, int length)
        {
            if((control & (1u << 27)) == 0 || (dst % width) != 0 || (src % width) != 0) return false;
            var bus = machine.SystemBus;
            var target = bus.WhatIsAt(dst);
            if(!(target?.Peripheral is MappedMemory) || (ulong)dst + (uint)length - 1 > target.RegistrationPoint.Range.EndAddress) return false;
            var source = bus.WhatIsAt(src);
            if((control & (1u << 26)) != 0)
            {
                if(!(source?.Peripheral is MappedMemory) || source.Peripheral == target.Peripheral ||
                    (ulong)src + (uint)length - 1 > source.RegistrationPoint.Range.EndAddress) return false;
                bus.ReadBytes(src, length, burst, 0);
            }
            else if(src != 0x40198008 || !(source?.Peripheral is IBesDmaFifoReader flash) || !flash.TryReadDma(width, burst, length)) return false;
            bus.WriteBytes(burst, dst, 0, length);
            return true;
        }

        private readonly IMachine machine;
        private readonly byte[] burst = new byte[0xfff * 4];
        private readonly uint[] words = new uint[0x1000 / 4];
        private uint complete, errors, enabled;
    }
}
