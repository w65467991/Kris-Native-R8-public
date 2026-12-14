using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Memory;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // IV654DSF uses separate active-low GPIO selects, but shares LCDC and SPI.
    public class BesPanelPins : IDoubleWordPeripheral, IKnownSize, IGPIOReceiver
    {
        public long Size => 0x1000;
        public BesPanelPins(IMachine machine, uint initial = uint.MaxValue) { this.machine = machine; this.initial = initial; Reset(); }
        public uint Levels => (outputs & direction) | (inputs & ~direction);
        private uint RawStatus => latched | (~(Levels ^ polarity) & ~edge);
        public uint Status => RawStatus & enabled & ~mask;
        public BesPinRouter Router { get; set; }
        public void Reset()
        {
            inputs = initial; outputs = direction = enabled = edge = polarity = latched = debounce = 0; mask = uint.MaxValue;
            Router?.Refresh();
        }
        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0: case 0xc: return outputs;
                case 4: case 0x10: return direction;
                case 0x18: case 0x30: return enabled;
                case 0x1c: case 0x34: return mask;
                case 0x20: case 0x38: return edge;
                case 0x24: case 0x3c: return polarity;
                case 0x28: case 0x48: return debounce;
                case 0x40: return Status;
                case 0x44: return RawStatus;
                case 0x50: return Levels;
                default: return 0;
            }
        }
        public void SetInput(int pin, bool high)
        {
            if(pin < 0 || pin > 31) throw new ArgumentOutOfRangeException(nameof(pin));
            uint bit = 1u << pin, before = Levels;
            inputs = high ? inputs | bit : inputs & ~bit;
            latched |= (Levels ^ before) & ~(Levels ^ polarity) & edge;
            Router?.Refresh();
        }
        public void Pulse(int pin, bool high, uint milliseconds, uint delay = 0)
        {
            if(delay == 0) SetInput(pin, high);
            else machine.ScheduleAction(TimeInterval.FromMilliseconds(delay), _ => SetInput(pin, high));
            machine.ScheduleAction(TimeInterval.FromMilliseconds((ulong)delay + milliseconds), _ => SetInput(pin, !high));
        }
        // Optical sensor interrupt is active low.
        public void OnGPIO(int number, bool value) => SetInput(number, !value);
        public void WriteDoubleWord(long offset, uint value)
        {
            switch(offset)
            {
                case 0: outputs |= value; break;
                case 4: direction |= value; break;
                case 0xc: outputs &= ~value; break;
                case 0x10: direction &= ~value; break;
                case 0x18: enabled &= ~value; break;
                case 0x30: enabled |= value; break;
                case 0x1c: mask &= ~value; break;
                case 0x34: mask |= value; break;
                case 0x20: edge &= ~value; break;
                case 0x38: edge |= value; break;
                case 0x24: polarity &= ~value; break;
                case 0x3c: polarity |= value; break;
                case 0x28: debounce &= ~value; break;
                case 0x48: debounce |= value; break;
                case 0x4c: latched &= ~value; break;
            }
            Router?.Refresh();
        }
        private uint inputs, outputs, direction, enabled, mask, edge, polarity, latched, debounce;
        private readonly IMachine machine;
        private readonly uint initial;
    }

    // The AP's common GPIO ISR reads all three bank status words in the PSC.
    public class BesPinRouter : IDoubleWordPeripheral, IKnownSize
    {
        public BesPinRouter(BesPanelPins bank0, BesPanelPins bank1, BesPanelPins bank2)
        { banks = new[] { bank0, bank1, bank2 }; }
        public GPIO IRQ { get; } = new GPIO();
        public long Size => 0x1000;
        public void Reset() { Array.Clear(words, 0, words.Length); IRQ.Unset(); }
        public uint ReadDoubleWord(long offset)
        {
            for(int i = 0; i < 3; i++) if(offset == status[i]) return banks[i].Status & words[masks[i] / 4];
            return words[offset / 4];
        }
        public void WriteDoubleWord(long offset, uint value) { words[offset / 4] = value; Refresh(); }
        public void Refresh() => IRQ.Set((ReadDoubleWord(status[0]) | ReadDoubleWord(status[1]) | ReadDoubleWord(status[2])) != 0);
        private readonly BesPanelPins[] banks;
        private readonly int[] masks = { 0xfc, 0x1a4, 0x1c8 }, status = { 0x108, 0x1a8, 0x1cc };
        private readonly uint[] words = new uint[1024];
    }

    public class BesDisplay : IDoubleWordPeripheral, IBytePeripheral, IKnownSize
    {
        public BesDisplay(IMachine machine, BesPanelPins pins)
        {
            this.machine = machine;
            this.pins = pins;
            Reset();
        }
        public long Size => 0x2000;
        public GPIO IRQ { get; } = new GPIO();
        public int FrameCount { get; private set; }
        public void Reset()
        {
            Array.Clear(words, 0, words.Length); Array.Clear(pixels, 0, pixels.Length);
            Array.Clear(packed, 0, packed.Length);
            Array.Clear(panelRegs, 0, panelRegs.Length);
            Array.Clear(firstRows, 0, firstRows.Length);
            screenTop = screenHeight = 0; writtenTop = writtenRows = -1;
            panelRegs[0x34] = 0x87; // IV654DSF silicon ID, probed at power-up
            rx.Clear(); serialPhase = 0; FrameCount = 0; IRQ.Unset();
        }

        public uint ReadDoubleWord(long offset)
        {
            if(offset == 0x100c) return rx.Count > 0 ? 7u : 3u;
            if(offset == 0x1008) return rx.Count == 0 ? 0u : rx.Dequeue();
            return words[offset / 4];
        }
        public byte ReadByte(long offset) => (byte)ReadDoubleWord(offset);
        public void WriteByte(long offset, byte value) => WriteDoubleWord(offset, value);

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 0x1c4) words[offset / 4] &= value;
            else words[offset / 4] = value;
            if(offset == 0x1008)
            {
                byte response = 0;
                if(serialPhase == 0) { command = (byte)value; serialPhase = 1; }
                else if(serialPhase == 1) { register = (byte)value; serialPhase = 2; }
                else
                {
                    if(command == 0x18) panelRegs[register] = (byte)value;
                    if(command == 0x19) response = panelRegs[register];
                    serialPhase = 0;
                }
                if(rx.Count < 16) rx.Enqueue(response);
            }
            if(offset == 0x280 && (value & 1) != 0)
            {
                if((byte)words[0x284 / 4] == 0x18)
                {
                    uint data = words[0x288 / 4];
                    panelRegs[data >> 24] = (byte)(data >> 16);
                }
                // IV654DSF row window: 02 | 00 2A 00 | first BE16 | last BE16.
                // Firmware packs each four serial bytes MSB first in a FIFO word.
                if(words[0x284 / 4] == 2 && (value >> 4) == 55 && words[0x288 / 4] >> 8 == 0x002a00)
                {
                    uint first = ((words[0x288 / 4] & 255) << 8) | (words[0x28c / 4] >> 24);
                    uint last = (words[0x28c / 4] >> 8) & 0xffff;
                    if(first <= last && last < Height)
                        for(int eye = 0; eye < 2; eye++)
                            if(EyeSelected(eye)) firstRows[eye] = (int)first;
                }
                words[0x1c4 / 4] |= 1u << 18; // QSPI command completion
            }
            if(offset == 0x224 && (value & 1) != 0)
            {
                Scanout();
                words[0x1c4 / 4] |= 0x00704000; // QSPI, frame and layer completion
            }
            IRQ.Set((words[0x1c4 / 4] & words[0x1c0 / 4]) != 0);
        }

        private void Scanout()
        {
            // Hardware sees one RGB888 unit for every six G4 pixels. The
            // visible-row pointer already includes the parallax and margin.
            foreach(var start in LayerStarts)
            {
                int pitchReg = start == 0xc0 ? 0xe0 : start == 0 ? 0x20 : start + 8;
                int sizeReg = start == 0xc0 ? 0xec : start == 0 ? 0x2c : start + 16;
                uint source = words[start / 4];
                int pitch = (int)(words[pitchReg / 4] & 0xffff);
                uint size = words[sizeReg / 4];
                int width = (int)(size & 0xfff) * 6, rows = (int)((size >> 16) & 0xfff);
                if(source == 0 || width != Width || pitch < Width / 2 || rows < 1 || rows > Height) continue;
                uint selected = ~pins.Levels;
                if((selected & EyePins) == 0) continue;
                // The firmware's logical screen is a row window of the panel:
                // StrixOS sends every full refresh to rows 60..279 (its default
                // screen-height setting) and partial updates to sub-windows of
                // it. Boot screens send the whole panel, which ends the window.
                if(rows == Height) screenHeight = 0;
                else if(screenHeight == 0 || rows >= screenHeight)
                {
                    screenTop = firstRows[EyeSelected(0) ? 0 : 1];
                    screenHeight = Math.Min(rows, Height - screenTop);
                }
                // A transfer is a strided region of RAM. Read the region once,
                // leaving the controller's pitch (including any margin) intact.
                int span = (rows - 1) * pitch + Width / 2;
                var bus = machine.SystemBus;
                var mapping = bus.WhatIsAt(source);
                bool contiguousRead = span <= 256 * 1024 && mapping?.Peripheral is MappedMemory &&
                    (ulong)source + (uint)span - 1 <= mapping.RegistrationPoint.Range.EndAddress;
                if(contiguousRead && sourceBytes.Length < span) sourceBytes = new byte[span];
                if(contiguousRead) bus.ReadBytes(source, span, sourceBytes, 0);
                bool changed = FrameCount == 0;
                for(int y = 0; y < rows; y++)
                {
                    int offset = contiguousRead ? y * pitch : 0;
                    var row = contiguousRead ? sourceBytes : bus.ReadBytes(source + (uint)(y * pitch), Width / 2);
                    for(int eye = 0; eye < 2; eye++)
                    {
                        if(!EyeSelected(eye)) continue;
                        int firstRow = rows == Height ? 0 : firstRows[eye];
                        if(firstRow + y >= Height) continue;
                        int dst = ((firstRow + y) * 2 + eye) * Width;
                        var packedRow = row.AsSpan(offset, Width / 2);
                        var previous = packed.AsSpan(dst / 2, Width / 2);
                        if(packedRow.SequenceEqual(previous)) continue;
                        changed = true;
                        packedRow.CopyTo(previous);
                        foreach(byte pair in packedRow)
                        {
                            pixels[dst++] = (byte)((pair >> 4) * 17);
                            pixels[dst++] = (byte)((pair & 15) * 17);
                        }
                    }
                }
                // frame.pgm shows the screen window when one is known, else the panel.
                int outputTop = screenHeight > 0 ? screenTop : 0;
                int outputRows = screenHeight > 0 ? screenHeight : Height;
                var dir = Environment.GetEnvironmentVariable("RAYNEO_RUN");
                if((changed || outputTop != writtenTop || outputRows != writtenRows) && dir != null)
                {
                    string path = Path.Combine(dir, "frame.pgm");
                    using(var stream = File.Create(path + ".tmp"))
                    {
                        stream.Write(Encoding.ASCII.GetBytes($"P5\n{2 * Width} {outputRows}\n255\n"));
                        stream.Write(pixels, outputTop * 2 * Width, outputRows * 2 * Width);
                    }
                    File.Move(path + ".tmp", path, true);
                    writtenTop = outputTop; writtenRows = outputRows;
                }
                if(FrameCount++ == 0) this.Log(LogLevel.Info, "First panel scanout: source 0x{0:X}, pitch {1}, {2} rows", source, pitch, rows);
                return;
            }
        }

        private const uint EyePins = (1u << 16) | (1u << 23);
        private const int Width = 540, Height = 280;
        private static readonly int[] LayerStarts = { 0xf4, 0xc0, 0x34, 0 };
        private readonly IMachine machine;
        private readonly BesPanelPins pins;
        private bool EyeSelected(int eye) => (pins.Levels & (1u << (eye == 0 ? 16 : 23))) == 0;
        private readonly int[] firstRows = new int[2];
        private int screenTop, screenHeight, writtenTop, writtenRows;
        private readonly byte[] pixels = new byte[2 * Width * Height], panelRegs = new byte[256];
        private readonly byte[] packed = new byte[Width * Height];
        private byte[] sourceBytes = new byte[Width / 2];
        private readonly uint[] words = new uint[0x2000 / 4];
        private readonly Queue<byte> rx = new Queue<byte>();
        private int serialPhase;
        private byte command, register;
    }
}
