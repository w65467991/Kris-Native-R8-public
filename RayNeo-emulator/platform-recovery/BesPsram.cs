using System;
using System.Collections.Generic;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Memory;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // The training pattern written through the command FIFO must be visible
    // through both CPU memory windows, and vice versa.
    public class BesPsram : IDoubleWordPeripheral, IKnownSize
    {
        public BesPsram(MappedMemory storage)
        {
            this.storage = storage;
            Reset();
        }

        public long Size => 0x9000;

        public void Reset()
        {
            Array.Clear(words, 0, words.Length);
            Array.Clear(mode, 0, mode.Length);
            mode[1] = 0x0d; // APMemory vendor ID
            asleep = false;
            tx.Clear();
            rx.Clear();
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0x8044: return (words[offset / 4] & ~(15u << 25)) | (3u << 25); // PHY ready
                case 0x404: return (asleep ? 0x20000u : 0x40000u) | (rx.Count == 0 ? 0x402u : 0x400u); // state, idle, RX empty flag
                case 0x18: return rx.Count == 0 ? 0u : rx.Dequeue();
                case 0x1c: return 0;
                default: return words[offset / 4];
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            switch(offset)
            {
                case 4:
                    Transfer(value & 0xff);
                    break;
                case 0x14:
                    if(tx.Count < 256) tx.Enqueue(value);
                    break;
                case 0x1c:
                    if((value & 1) != 0) tx.Clear();
                    if((value & 2) != 0) rx.Clear();
                    break;
                default:
                    // Automatic power-down on: the next access wakes the chip. It is not seen here, so it is awake at once.
                    if(offset == 0x24 && (value & 2) != 0) asleep = false;
                    words[offset / 4] = value;
                    break;
            }
        }

        private void Transfer(uint command)
        {
            long address = words[2] & 0x3ffffff;
            int length = (int)(words[3] & 0xff);
            switch(command)
            {
                case 1:
                    for(int i = 0; i < length && tx.Count > 0 && address + 4 <= storage.Size; i++, address += 4)
                        storage.WriteDoubleWord(address, tx.Dequeue());
                    tx.Clear();
                    break;
                case 2:
                    rx.Clear();
                    for(int i = 0; i < length && address + 4 <= storage.Size; i++, address += 4)
                        rx.Enqueue(storage.ReadDoubleWord(address));
                    break;
                case 0x10: asleep = true; break;  // hal_psram_mc_set_cmd_pd 0x10a44c; hal_psram_sleep waits for state 2
                case 0x20: asleep = false; break; // ..._nop 0x10a45c
                case 5:
                    mode[address & 31] = (byte)length;
                    break;
                case 6:
                    rx.Clear();
                    rx.Enqueue(mode[address & 31]);
                    break;
            }
        }

        private bool asleep;
        private readonly MappedMemory storage;
        private readonly byte[] mode = new byte[32];
        private readonly uint[] words = new uint[0x9000 / 4];
        private readonly Queue<uint> tx = new Queue<uint>(), rx = new Queue<uint>();
    }
}
