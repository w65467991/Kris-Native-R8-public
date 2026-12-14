using System;
using System.Collections.Generic;
using System.IO;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Memory;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public abstract class BesFlashController : IDoubleWordPeripheral, IBytePeripheral, IKnownSize, IBesDmaFifoReader
    {
        public long Size => 0x1000;
        public GPIO RxRequest { get; } = new GPIO();
        private void UpdateRequest() => RxRequest.Set((words[0x1c / 4] & 4) != 0 && rx.Count != 0);
        private int ReadWidth
        {
            get
            {
                uint dma = (words[0x1c / 4] >> 16) & 3;
                uint fifo = (words[0x204 / 4] >> 17) & 3;
                return 1 << (int)Math.Min(2u, dma != 0 ? dma : fifo);
            }
        }

        public bool TryReadDma(int width, byte[] buffer, int count)
        {
            if((width != 1 && (width != 4 || ReadWidth != width)) || count > rx.Count) return false;
            for(int i = 0; i < count; i++) buffer[i] = rx.Dequeue();
            UpdateRequest();
            return true;
        }

        public byte ReadByte(long offset)
        {
            if(offset == 8 || offset == 0x10)
            {
                byte value = rx.Count == 0 ? (byte)0 : rx.Dequeue();
                UpdateRequest();
                return value;
            }
            return (byte)(ReadDoubleWord(offset & ~3L) >> (8 * (int)(offset & 3)));
        }

        public void WriteByte(long offset, byte value)
        {
            if(offset == 8) Push(value);
            else WriteDoubleWord(offset & ~3L, (uint)value << (8 * (int)(offset & 3)));
        }

        public virtual void Reset()
        {
            Array.Clear(words, 0, words.Length);
            rx.Clear();
            tx.Clear();
            RxRequest.Unset();
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0x0c:
                    return (uint)(0x3e02 | (rx.Count == 0 ? 8 : 0) | (Math.Min(rx.Count, 31) << 4));
                case 0x08:
                case 0x10:
                    int width = ReadWidth;
                    uint result = 0;
                    for(int i = 0; i < width && rx.Count > 0; i++) result |= (uint)rx.Dequeue() << (8 * i);
                    UpdateRequest();
                    return result;
                default:
                    return words[offset / 4];
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            switch(offset)
            {
                case 0:
                    uint count = (words[1] >> 12) & 0x1fff;
                    if((words[1] & 1) != 0) count = (value & 0x100) != 0 ? (value >> 13) & 0x1fff : 0;
                    rx.Clear();
                    Execute((byte)value, value >> 8, count);
                    // WREN has no data phase. The HAL preloads the first TX
                    // bytes *before* WREN and sends PAGE PROGRAM afterwards.
                    if((byte)value != 0x06) tx.Clear();
                    break;
                case 8:
                    Push((byte)value);
                    if((words[0x1c / 4] & 2) != 0)
                    {
                        Push((byte)(value >> 8)); Push((byte)(value >> 16)); Push((byte)(value >> 24));
                    }
                    break;
                case 0x18:
                    if((value & 1) != 0) rx.Clear();
                    if((value & 2) != 0) tx.Clear();
                    break;
                default:
                    words[offset / 4] = value;
                    break;
            }
            UpdateRequest();
        }

        protected virtual void Push(byte value) { if(tx.Count < 8192) tx.Enqueue(value); }
        protected abstract void Execute(byte opcode, uint address, uint count);
        protected readonly uint[] words = new uint[0x1000 / 4];
        protected readonly Queue<byte> rx = new Queue<byte>(), tx = new Queue<byte>();
    }

    // The 16 MiB AP NOR has two interleaved 8 MiB dies. The BTH NOR has one.
    public class BesNorController : BesFlashController
    {
        public BesNorController(MappedMemory storage, byte capacityCode)
        {
            this.storage = storage;
            id = new byte[] { 0xc8, 0x60, capacityCode };
        }

        public override void Reset()
        {
            base.Reset();
            status1 = status2 = 0;
            programRemaining = 0;
        }

        protected override void Push(byte value)
        {
            if(programRemaining == 0) { base.Push(value); return; }
            var offset = programBase + (programIndex++ % pageBytes);
            if(offset < storage.Size) storage.WriteByte(offset, (byte)(storage.ReadByte(offset) & value));
            if(--programRemaining == 0) status1 &= 0xfd;
        }

        protected override void Execute(byte opcode, uint address, uint count)
        {
            bool dual = (words[0x204 / 4] & (1 << 19)) != 0;
            switch(opcode)
            {
                case 0x06: status1 |= 2; break;
                case 0x04: status1 &= 0xfd; break;
                case 0x20: case 0x52: case 0xd8:
                    if((status1 & 2) == 0) break;
                    uint block = (opcode == 0x20 ? 4096u : opcode == 0x52 ? 32768u : 65536u) * (dual ? 2u : 1u);
                    uint start = address & ~(block - 1);
                    if(start + block <= storage.Size) storage.SetRange(start, block, 0xff);
                    status1 &= 0xfd;
                    break;
                case 0x02: case 0xa2: case 0x32:
                    if((status1 & 2) == 0) break;
                    pageBytes = dual ? 512u : 256u;
                    programBase = address & ~(pageBytes - 1); programIndex = address - programBase;
                    programRemaining = (words[1] >> 12) & 0x1fff;
                    while(tx.Count != 0 && programRemaining != 0) Push(tx.Dequeue());
                    break;
                case 0x01:
                case 0x31:
                    if((status1 & 2) == 0) break;
                    if(opcode == 0x01 && tx.Count > 0) status1 = (byte)(tx.Dequeue() & 0xfc);
                    if(tx.Count > 0) status2 = tx.Dequeue();
                    status1 &= 0xfd;
                    break;
                case 0x9f: case 0x05: case 0x35: case 0x4b:
                    for(int i = 0; i < count; i++)
                    {
                        int index = dual ? i / 2 : i;
                        byte b = 0;
                        if(opcode == 0x9f && index < id.Length) b = id[index];
                        if(opcode == 0x05) b = status1;
                        if(opcode == 0x35) b = status2;
                        if(dual) b = (byte)(((i % 2 == 0 ? b >> 4 : b) & 15) * 17);
                        rx.Enqueue(b);
                    }
                    break;
                case 0x03: case 0x0b: case 0x3b: case 0x6b: case 0xbb: case 0xeb:
                    for(int i = 0; i < count; i++) rx.Enqueue(storage.ReadByte((address + i) % storage.Size));
                    break;
            }
        }

        private readonly MappedMemory storage;
        private readonly byte[] id;
        private byte status1, status2;
        private uint programRemaining, programBase, programIndex, pageBytes;
    }

    // Geometry from StrixOS 1.0.4.12's NAND descriptor: GD ID C8 81 C8,
    // 128 MiB, 2 KiB data + 128 spare bytes/page, 64 pages/erase block.
    public class BesNandController : BesFlashController
    {
        public BesNandController(MappedMemory cache)
        {
            this.cache = cache;
            Reset();
        }

        public void LoadFonts(string path) => LoadPartition(path, 160, 0x40);
        public void LoadResources(string path) => LoadPartition(path, 80, 0x2840, 0x6040);

        public void SaveState(string path)
        {
            using var writer = new BinaryWriter(new FileStream(path, FileMode.CreateNew));
            writer.Write(pages.Count);
            foreach(var entry in pages)
            {
                writer.Write(entry.Key);
                writer.Write(entry.Value);
            }
        }

        public void LoadState(string path)
        {
            using var reader = new BinaryReader(File.OpenRead(path));
            int count = reader.ReadInt32();
            if(count < 0 || count > 65536 || reader.BaseStream.Length != 4L + count * (4L + PageSize))
                throw new InvalidDataException("Invalid NAND snapshot size");
            var snapshot = new Dictionary<uint, byte[]>(count);
            for(int i = 0; i < count; i++)
            {
                uint page = reader.ReadUInt32();
                if(page >= 65536 || !snapshot.TryAdd(page, reader.ReadBytes(PageSize)))
                    throw new InvalidDataException("Invalid NAND snapshot page");
            }
            pages.Clear();
            foreach(var entry in snapshot) pages.Add(entry.Key, entry.Value);
        }

        private void LoadPartition(string path, int blocks, params uint[] starts)
        {
            var page = new byte[2048];
            using var image = File.OpenRead(path);
            if(image.Length != blocks * 131072) throw new InvalidDataException("Unexpected NAND partition size");
            for(uint n = 0; n < image.Length / 2048; n++)
            {
                image.ReadExactly(page);
                if(Array.TrueForAll(page, b => b == 0xff)) continue;
                var data = new byte[PageSize]; Array.Fill(data, (byte)0xff); Array.Copy(page, data, 2048);
                foreach(var start in starts) pages[start + n] = data;
            }
        }

        public override void Reset()
        {
            base.Reset();
            Array.Clear(features, 0, features.Length);
            features[0xb0] = 0x10;
            remaining = 0;
            cache.SetRange(0, PageSize, 0xff);
        }

        protected override void Push(byte value)
        {
            if(remaining == 0) { base.Push(value); return; }
            if(column < PageSize) cache.WriteByte(column, value);
            column++;
            remaining--;
        }

        protected override void Execute(byte opcode, uint address, uint count)
        {
            remaining = 0;
            uint page = address & 0xffff;
            switch(opcode)
            {
                case 0xff: Reset(); break;
                case 0x06: features[0xc0] |= 2; break;
                case 0x04: features[0xc0] &= 0xfd; break;
                case 0x9f:
                    byte[] id = { 0xc8, 0x81, 0xc8 };
                    for(int i = 0; i < count; i++) rx.Enqueue(i < 3 ? id[i] : (byte)0xff);
                    break;
                case 0x0f:
                    byte feature = tx.Count == 0 ? (byte)address : tx.Dequeue();
                    for(int i = 0; i < count; i++) rx.Enqueue(features[feature]);
                    break;
                case 0x1f:
                    if(tx.Count >= 2) features[tx.Dequeue()] = tx.Dequeue();
                    break;
                case 0x13:
                    if(pages.TryGetValue(page, out var data)) cache.WriteBytes(0, data);
                    else cache.SetRange(0, PageSize, 0xff);
                    break;
                case 0x03: case 0x0b: case 0x3b: case 0x6b: case 0xbb: case 0xeb:
                    int col = (int)(address & 0xfff);
                    int available = Math.Min((int)count, Math.Max(0, PageSize - col));
                    if(available > 0) foreach(byte b in cache.ReadBytes(col, available)) rx.Enqueue(b);
                    for(int i = available; i < count; i++) rx.Enqueue(0xff);
                    break;
                case 0x02: case 0x32: case 0x84: case 0x34:
                    if(opcode == 0x02 || opcode == 0x32) cache.SetRange(0, PageSize, 0xff);
                    column = address & 0xfff;
                    remaining = count;
                    while(tx.Count > 0 && remaining > 0) Push(tx.Dequeue());
                    break;
                case 0x10:
                    if((features[0xc0] & 2) == 0) break;
                    var programmed = cache.ReadBytes(0, PageSize);
                    if(pages.TryGetValue(page, out var old))
                        for(int i = 0; i < PageSize; i++) programmed[i] &= old[i];
                    pages[page] = programmed;
                    features[0xc0] &= 0xfd;
                    break;
                case 0xd8:
                    if((features[0xc0] & 2) == 0) break;
                    for(uint i = 0; i < 64; i++) pages.Remove((page & ~63u) + i);
                    features[0xc0] &= 0xfd;
                    break;
            }
        }

        private const int PageSize = 2048 + 128;
        private readonly MappedMemory cache;
        private readonly Dictionary<uint, byte[]> pages = new Dictionary<uint, byte[]>();
        private readonly byte[] features = new byte[256];
        private uint column, remaining;
    }
}
