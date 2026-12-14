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
        // Recovery copy: an erase / program asks BoardPower first (record, power cut), and the chip
        // select that the AP NOR and the BTH NOR share in the records is told apart by "name".
        // The owner's glasses answer C8 63 17 (read by firmware 108 through hal_norflash_get_id 0x100F88): entry 6 of the
        // stock's table of known chips (0x20100B60), 8 MiB, up to 166 MHz. memoryType 0x60 is the C8 60 17 of entry 4.
        public BesNorController(IMachine machine, MappedMemory storage, byte capacityCode, string name = "nor", byte memoryType = 0x60)
        {
            this.machine = machine; this.name = name;
            this.storage = storage;
            id = new byte[] { 0xc8, memoryType, capacityCode };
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
            if(BoardPower.Off) return;
            var offset = programBase + (programIndex++ % pageBytes);
            if(offset < storage.Size) storage.WriteByte(offset, (byte)(storage.ReadByte(offset) & value));
            if(--programRemaining == 0)
            {
                status1 &= 0xfd;
                if(cut == CutMode.After) BoardPower.Stop(machine, "power-cut");
                else if(name == "nor" && programBase >= 0x180000 && programBase < 0x190000) LogFlags();
            }
            else if(cut == CutMode.Torn && programRemaining <= programTotal / 2) BoardPower.Stop(machine, "power-cut");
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
                    if(BoardPower.Off) break;
                    cut = BoardPower.Begin(machine, Region(start), "erase", start, block);
                    if(cut == CutMode.Before) { BoardPower.Stop(machine, "power-cut"); break; }
                    uint length = cut == CutMode.Torn ? block / 2 : block;
                    if(start + block <= storage.Size) storage.SetRange(start, length, 0xff);
                    status1 &= 0xfd;
                    if(cut != CutMode.None) BoardPower.Stop(machine, "power-cut");
                    break;
                case 0x02: case 0xa2: case 0x32:
                    if((status1 & 2) == 0) break;
                    pageBytes = dual ? 512u : 256u;
                    programBase = address & ~(pageBytes - 1); programIndex = address - programBase;
                    programTotal = programRemaining = (words[1] >> 12) & 0x1fff;
                    if(BoardPower.Off) { programRemaining = 0; break; }
                    cut = BoardPower.Begin(machine, Region(programBase), "program", address, programRemaining);
                    if(cut == CutMode.Before) { programRemaining = 0; BoardPower.Stop(machine, "power-cut"); break; }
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

        // For the runner's monitor script (recovery-run/chain.py).
        public string StopReason => BoardPower.Reason;
        public int FlashOperations => BoardPower.Total;
        public void CutPower(string specification) => BoardPower.SetCut(specification);
        public void Note(string text) => BoardPower.Log(machine, text);
        public void EndBoot() => BoardPower.Flush(machine);

        // Partition table of the recovery image (file offset 0x2d30c, 512-byte pages) and of the AP.
        private string Region(uint address)
        {
            if(name != "nor") return name;
            string region = "bl";
            foreach(var (start, label) in Partitions) if(address >= start) region = label;
            return region;
        }
        private static readonly (uint, string)[] Partitions =
        {
            (0x40000, "slot0"), (0xe0000, "slot1"), (0x180000, "ota_info"), (0x188000, "ota_flag"), (0x190000, "ap"),
            (0xb80000, "rn_log"), (0xbb0000, "data"), (0xc10000, "apc1"), (0xe10000, "hifi"), (0xfd0000, "smf"),
            (0xff8000, "misc"), (0xffa000, "bootinfo"), (0xffc000, "factory")
        };
        private void LogFlags()
        {
            uint W(uint a) => storage.ReadDoubleWord(a);
            string now = $"info {W(0x180000):x8} {W(0x180004):x8} flag magic {W(0x188020):x8} state {W(0x188024):x8} "
                + $"+28 {W(0x188028):x8} {W(0x18802c):x8} {W(0x188030):x8} {W(0x188034):x8} attempts {W(0x188038):x8} nand {W(0x188040):x8} {W(0x188044):x8}";
            if(now != flags) BoardPower.Log(machine, $"op {BoardPower.Total} {now}");
            flags = now;
        }
        private string flags = "";
        private readonly IMachine machine;
        private readonly string name;
        private CutMode cut;
        private uint programTotal;
        private readonly MappedMemory storage;
        private readonly byte[] id;
        private byte status1, status2;
        private uint programRemaining, programBase, programIndex, pageBytes;
    }

    // Geometry from StrixOS 1.0.4.12's NAND descriptor: GD ID C8 81 C8,
    // 128 MiB, 2 KiB data + 128 spare bytes/page, 64 pages/erase block.
    public class BesNandController : BesFlashController
    {
        public BesNandController(IMachine machine, MappedMemory cache)
        {
            this.machine = machine;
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
                    if((features[0xc0] & 2) == 0 || BoardPower.Off) break;
                    var cutProgram = BoardPower.Begin(machine, Region(page), "program", page, 1);
                    if(cutProgram == CutMode.Before) { BoardPower.Stop(machine, "power-cut"); break; }
                    var programmed = cache.ReadBytes(0, PageSize);
                    if(cutProgram == CutMode.Torn) for(int i = 1024; i < PageSize; i++) programmed[i] = 0xff;
                    if(pages.TryGetValue(page, out var old))
                        for(int i = 0; i < PageSize; i++) programmed[i] &= old[i];
                    pages[page] = programmed;
                    features[0xc0] &= 0xfd;
                    if(cutProgram != CutMode.None) BoardPower.Stop(machine, "power-cut");
                    break;
                case 0xd8:
                    if((features[0xc0] & 2) == 0 || BoardPower.Off) break;
                    var cutErase = BoardPower.Begin(machine, Region(page), "erase", page & ~63u, 64);
                    if(cutErase == CutMode.Before) { BoardPower.Stop(machine, "power-cut"); break; }
                    for(uint i = 0; i < (cutErase == CutMode.Torn ? 32u : 64u); i++) pages.Remove((page & ~63u) + i);
                    features[0xc0] &= 0xfd;
                    if(cutErase != CutMode.None) BoardPower.Stop(machine, "power-cut");
                    break;
            }
        }

        // nand_partition rows of the recovery (file offset 0x2f728) and of the 1.0.4.12 AP, in pages.
        private static string Region(uint page) =>
            page < 0x40 ? "nand_map" : page < 0x2840 ? "nand_font" : page < 0x3c40 ? "nand_resource_a" : page < 0x6040 ? "nand_ota"
            : page < 0x7440 ? "nand_resource_b" : page < 0xfb00 ? "nand_data" : "nand_spare";
        private readonly IMachine machine;
        private const int PageSize = 2048 + 128;
        private readonly MappedMemory cache;
        private readonly Dictionary<uint, byte[]> pages = new Dictionary<uint, byte[]>();
        private readonly byte[] features = new byte[256];
        private uint column, remaining;
    }
}
