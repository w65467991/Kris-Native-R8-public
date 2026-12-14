using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // CMU inter-core doorbells and the AP-facing bootstrap of the audio DSP.
    // The AP provides vring1; the remote provides vring0 in its own SRAM.
    // This models the transport, not execution of the Xtensa instruction set.
    public class BesAudioIpc : IDoubleWordPeripheral, IKnownSize
    {
        public BesAudioIpc(IMachine machine)
        {
            this.machine = machine;
            runDirectory = Environment.GetEnvironmentVariable("RAYNEO_RUN");
            recorder = new LimitTimer(machine.ClockSource, 1000, this, "record frames", limit: 20,
                                      workMode: WorkMode.Periodic, eventEnabled: true);
            recorder.LimitReached += RecordFrame;
        }
        public long Size => 8;
        public GPIO AudioRx { get; } = new GPIO();
        public GPIO AudioDone { get; } = new GPIO();
        public GPIO CpRx { get; } = new GPIO();
        public GPIO CpDone { get; } = new GPIO();
        public GPIO ApRx { get; } = new GPIO();
        public GPIO ApDone { get; } = new GPIO();

        public void Reset()
        {
            signals = resource = 0; booted = advertised = false;
            StopRecord(); micOpen = false;
            received = sent = 0; pools.Clear(); responses.Clear(); Update();
        }
        public uint ReadDoubleWord(long offset) => signals;
        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 4) signals &= ~value;
            else
            {
                signals |= value;
                if((value & 8) != 0) Consume();
                if((value & 1) != 0) signals &= ~0x201u; // host consumed audio RX
            }
            Update();
        }

        private void Consume()
        {
            var bus = machine.SystemBus;
            uint host = bus.ReadDoubleWord(HostPointer);
            if(host == 0) return;
            uint capacity = bus.ReadWord(host + 6), read = bus.ReadWord(host), write = bus.ReadWord(host + 2);
            if(capacity < 2 || capacity > 64 || read >= capacity || write >= capacity) return;
            uint descriptors = bus.ReadDoubleWord(host + 8);
            while(read != write)
            {
                uint desc = descriptors + 12 * read;
                uint length = bus.ReadDoubleWord(desc + 4), payload = bus.ReadDoubleWord(desc + 8);
                if(length == 0 && payload == 0xffffff10) Boot(host);
                else if(length == 0 && booted) ServiceRings();
                read = (read + 1) % capacity;
                bus.WriteWord(host, (ushort)read);
            }
            signals = (signals & ~8u) | 0x40;
        }

        private void Boot(uint host)
        {
            var bus = machine.SystemBus;
            uint start = bus.ReadDoubleWord(host + 16), end = bus.ReadDoubleWord(host + 20);
            if(end < start || end - start > 0x10000) return;
            for(uint table = start; table + 0x110 <= end; table += 0x110)
            {
                if(bus.ReadDoubleWord(table) != 3) continue; // AP <-> audio table
                if(!booted)
                {
                    // peer config: host read index, remote write index, queue size,
                    // pointer to 12-byte message descriptors, resource table bounds.
                    bus.WriteDoubleWord(RemoteConfig, 0);
                    bus.WriteDoubleWord(RemoteConfig + 4, 8u << 16);
                    bus.WriteDoubleWord(RemoteConfig + 8, RemoteConfig + 0x40);
                    bus.WriteDoubleWord(RemoteConfig + 16, start);
                    bus.WriteDoubleWord(RemoteConfig + 20, end);
                    bus.WriteDoubleWord(HostPointer + 4, RemoteConfig);
                    bus.WriteDoubleWord(table + 0x5c, Trace);
                    bus.WriteDoubleWord(table + 0x60, 0x800);
                    bus.WriteDoubleWord(table + 0xa8, 8); // vring alignment
                    bus.WriteDoubleWord(table + 0xac, 8); // descriptors
                    bus.WriteDoubleWord(table + 0xb0, uint.MaxValue);
                    bus.WriteDoubleWord(table + 0xd0, 512);
                    bus.WriteDoubleWord(table + 0xa4, Ring); // publish last
                    resource = table;
                    booted = true;
                    this.Log(LogLevel.Info, "Published audio RPTUN vring for table 0x{0:X8}", table);
                }
                Notify(0xffffff10);
                break;
            }
        }

        // The AP owns both avail rings. As the remote virtio device we take
        // available descriptors and publish completions in their used rings.
        // This board negotiates eight descriptors, 8-byte alignment, 512-byte buffers.
        private void ServiceRings()
        {
            var bus = machine.SystemBus;
            uint tx = bus.ReadDoubleWord(resource + 0xb8);
            if(tx == 0 || bus.ReadDoubleWord(resource + 0xc0) != 8) return;
            bool consumed = false;
            for(int i = 0; i < 8 && Peek(tx, received, false, out var id, out var addr, out var size); i++)
            {
                uint destination = bus.ReadDoubleWord(addr + 4);
                int length = bus.ReadWord(addr + 12);
                if(length + 16 <= size && destination == NameService && length == 40)
                {
                    string name = Encoding.ASCII.GetString(bus.ReadBytes(addr + 16, 32)).TrimEnd('\0');
                    this.Log(LogLevel.Info, "Audio RPMsg name service: {0}, endpoint {1}, flags {2}", name,
                        bus.ReadDoubleWord(addr + 48), bus.ReadDoubleWord(addr + 52));
                }
                else if(destination == MediaEndpoint && length + 16 <= size)
                    ReceiveMedia(bus.ReadDoubleWord(addr), addr + 16, length);
                Complete(tx, ref received, id, size);
                consumed = true;
            }
            if(consumed) Notify(0xffffff00 | bus.ReadDoubleWord(resource + 0xc4));
            if(!advertised && Peek(Ring, sent, true, out var slot, out var buffer, out var capacity) && capacity >= 56)
            {
                // The 1.0.4.12 audio image names its AP media endpoint smf_m55c0_hifi4.
                var name = new byte[40]; Encoding.ASCII.GetBytes("smf_m55c0_hifi4").CopyTo(name, 0);
                BitConverter.GetBytes(MediaEndpoint).CopyTo(name, 32); // RPMSG_NS_CREATE
                Publish(slot, buffer, NameService, name);
                advertised = true;
            }
            while(responses.Count != 0 && Peek(Ring, sent, true, out var id, out var address, out var bytes))
            {
                var reply = responses.Peek();
                if(reply.Item2.Length + 16 > bytes) break;
                responses.Dequeue();
                Publish(id, address, reply.Item1, reply.Item2);
            }
        }

        private void Publish(uint slot, uint buffer, uint destination, byte[] data)
        {
            var bus = machine.SystemBus;
            bus.WriteDoubleWord(buffer, MediaEndpoint); bus.WriteDoubleWord(buffer + 4, destination);
            bus.WriteDoubleWord(buffer + 8, 0); bus.WriteDoubleWord(buffer + 12, (uint)data.Length);
            bus.WriteBytes(data, buffer + 16);
            Complete(Ring, ref sent, slot, (uint)(16 + data.Length));
            Notify(0xffffff00 | bus.ReadDoubleWord(resource + 0xb0));
        }

        private void ReceiveMedia(uint sender, uint address, int length)
        {
            var bus = machine.SystemBus;
            // The five-byte control message publishes the inter-core service
            // block. Each participating CPU owns one bit in its ready byte.
            if(length == 5 && bus.ReadByte(address) == 0)
            {
                uint block = BitConverter.ToUInt32(bus.ReadBytes(address + 1, 4), 0);
                if(block >= 0x23c00000 && block <= 0x23c1fff0 && (block & 3) == 0 &&
                   bus.ReadDoubleWord(block) == 0xbe5be5be)
                {
                    bus.WriteByte(block + 15, (byte)(bus.ReadByte(block + 15) | (1 << 4)));
                    this.Log(LogLevel.Info, "Attached audio inter-core service block at 0x{0:X8}", block);
                }
                return;
            }
            if(length < 8) return;
            byte[] msg = bus.ReadBytes(address, length);
            uint header = BitConverter.ToUInt32(msg, 0);
            int command = (int)(header & 0xfff);
            if(((header >> 16) & 0xfff) != length || (header >> 28) != 4) return;
            // The AP pool client's synchronous alloc carries its return cookie
            // at +16, eight name bytes at +24 and a device address at +40.
            if(command == 0x20 && length == 48 && (msg[7] & 15) == 2)
            {
                uint size = BitConverter.ToUInt32(msg, 32), alignment = BitConverter.ToUInt32(msg, 36);
                ulong name = BitConverter.ToUInt64(msg, 24);
                uint location = AllocatePool(name, size, alignment);
                BitConverter.GetBytes(location).CopyTo(msg, 40);
                BitConverter.GetBytes(0u).CopyTo(msg, 44);
                // MsgToResponse: odd message ID, reversed CPU IDs, result bit 5.
                Respond(sender, msg, location != 0);
                this.Log(LogLevel.Info, "Audio pool {0}: {1} bytes at 0x{2:X8}", Encoding.ASCII.GetString(msg, 24, 8).TrimEnd('\0'), size, location);
            }
            else if(command == 0x22 && length >= 24)
            {
                // Asynchronous free has an 8-byte SMF header and a 16-byte body.
                ulong name = BitConverter.ToUInt64(msg, 8);
                if(name == RecordName) StopRecord();
                pools.Remove(name);
            }
            else if(command == 0x90 && length >= 32)
            {
                string stream = Encoding.ASCII.GetString(msg, 24, 8).TrimEnd('\0');
                bool supported = false;
                if(stream == "mic0") supported = micOpen = true;
                if(stream == "arec2" && micOpen && runDirectory != null)
                {
                    string options = Encoding.ASCII.GetString(msg, 32, length - 32);
                    supported = options.Contains("rate=#16000,ch=#2,bits=#16") && options.Contains("keys=opus,br=#96000,dms=#200");
                    if(supported) StartRecord();
                }
                Respond(sender, msg, supported);
            }
            else if(command == 0x92 && length >= 16)
            {
                string stream = Encoding.ASCII.GetString(msg, 8, 8).TrimEnd('\0');
                if(stream == "arec2") StopRecord();
                if(stream == "mic0") micOpen = false;
                Respond(sender, msg, stream == "arec2" || stream == "mic0");
            }
            else this.Log(LogLevel.Debug, "Audio SMF message: {0}", BitConverter.ToString(msg));
        }

        private void Respond(uint sender, byte[] msg, bool success)
        {
            uint header = BitConverter.ToUInt32(msg, 0);
            uint result = (header & 0x0fff0fff) | ((header & 0xf0000000) >> 16) | ((header & 0xf000) << 16) | 1u;
            BitConverter.GetBytes(result).CopyTo(msg, 0);
            msg[7] = (byte)((msg[7] & ~0x20) | (success ? 0x20 : 0));
            responses.Enqueue(Tuple.Create(sender, msg));
        }

        private void StartRecord()
        {
            StopRecord();
            captureFile = "dsp-" + Guid.NewGuid().ToString("N") + ".opus-frames";
            captureOffset = 0;
            string status = Path.Combine(runDirectory, "dsp-recorder");
            File.WriteAllText(status + ".tmp", captureFile); File.Move(status + ".tmp", status, true);
            recorder.Enabled = true;
        }

        private void StopRecord()
        {
            recorder.Enabled = false;
            if(captureFile != null) File.Delete(Path.Combine(runDirectory, "dsp-recorder"));
            captureFile = null;
        }

        private void RecordFrame()
        {
            if(!pools.TryGetValue(RecordName, out var pool) || pool.Item2 != 9216) return;
            uint fifo = pool.Item1;
            var bus = machine.SystemBus;
            // The AP initializes its shared queue. Publish the writer's media
            // only after the reader has installed the queue header and offsets.
            if(bus.ReadDoubleWord(fifo) != FifoMagic || bus.ReadDoubleWord(fifo + 8) != 16 || bus.ReadDoubleWord(fifo + 0x10) != 8192) return;
            if(bus.ReadDoubleWord(fifo + 0x170) != FifoMagic)
            {
                uint media = fifo + bus.ReadDoubleWord(fifo + 0x20);
                bus.WriteDoubleWord(media + 4, 48); bus.WriteDoubleWord(media + 8, 0x7375706f); // opus
                bus.WriteDoubleWord(media + 16, 1); bus.WriteDoubleWord(media + 32, 16000); bus.WriteByte(media + 36, 2);
                bus.WriteWord(media + 40, 200); bus.WriteWord(media + 42, 2048);
                bus.WriteDoubleWord(fifo + 0x158, fifo); bus.WriteWord(fifo + 0x150, 1);
                bus.WriteDoubleWord(fifo + 0x140, FifoMagic); bus.WriteDoubleWord(fifo + 0x170, FifoMagic);
                this.Log(LogLevel.Info, "Published 16 kHz stereo Opus recorder format");
            }
            uint write = bus.ReadDoubleWord(fifo + 0x144), read = bus.ReadDoubleWord(fifo + 0x44);
            if(unchecked(write - read) >= 16) return;
            string path = Path.Combine(runDirectory, captureFile);
            if(!File.Exists(path)) return;
            using var input = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            if(input.Length < captureOffset + 240) return;
            var packet = new byte[240]; input.Position = captureOffset; input.ReadExactly(packet);
            uint slot = write % 16;
            uint desc = fifo + 0x180 + slot * 40, data = 0x400 + slot * 512;
            // haveHead=1 requests the Opus packet-file envelope. The stock
            // media reader removes its two big-endian words before passing
            // 240-byte packets to the recorder application and RNLink.
            bus.WriteDoubleWord(fifo + data, 0xf0000000); // length: 00 00 00 f0
            bus.WriteDoubleWord(fifo + data + 4, 0);      // no range checksum
            bus.WriteBytes(packet, fifo + data + 8); bus.WriteDoubleWord(desc, 248);
            bus.WriteDoubleWord(desc + 8, write * 20); bus.WriteDoubleWord(desc + 0x14, data);
            bus.WriteDoubleWord(desc + 0x18, write * 248); bus.WriteDoubleWord(fifo + 0x148, (write + 1) * 248);
            bus.WriteDoubleWord(fifo + 0x144, write + 1);
            captureOffset += 240;
            if(write == 0) this.Log(LogLevel.Info, "First microphone packet delivered to stock recorder FIFO");
        }

        private uint AllocatePool(ulong name, uint size, uint alignment)
        {
            if(size == 0 || size > PoolEnd - PoolStart || alignment == 0 || alignment > 4096 || (alignment & (alignment - 1)) != 0) return 0;
            if(pools.TryGetValue(name, out var previous)) return previous.Item2 == size ? previous.Item1 : 0;
            uint candidate = PoolStart;
            var ranges = new List<Tuple<uint,uint>>(pools.Values);
            ranges.Sort((a, b) => a.Item1.CompareTo(b.Item1));
            foreach(var range in ranges)
            {
                candidate = (candidate + alignment - 1) & ~(alignment - 1);
                if(candidate + size <= range.Item1) break;
                candidate = range.Item1 + range.Item2;
            }
            candidate = (candidate + alignment - 1) & ~(alignment - 1);
            if(candidate + size > PoolEnd) return 0;
            machine.SystemBus.WriteBytes(new byte[size], candidate);
            pools.Add(name, Tuple.Create(candidate, size));
            return candidate;
        }

        private bool Peek(uint ring, ushort index, bool writable, out uint id, out uint addr, out uint size)
        {
            var bus = machine.SystemBus;
            id = addr = size = 0;
            if(index == bus.ReadWord(ring + 130)) return false;
            id = bus.ReadWord(ring + 132u + 2u * (uint)(index % 8));
            if(id >= 8) return false;
            uint desc = ring + 16 * id;
            addr = bus.ReadDoubleWord(desc); size = bus.ReadDoubleWord(desc + 8);
            return bus.ReadDoubleWord(desc + 4) == 0 && addr != 0 && size >= 16 && size <= 512 &&
                   bus.ReadWord(desc + 12) == (writable ? 2 : 0);
        }

        private void Complete(uint ring, ref ushort index, uint id, uint length)
        {
            var bus = machine.SystemBus;
            uint entry = ring + 156u + 8u * (uint)(index % 8);
            bus.WriteDoubleWord(entry, id); bus.WriteDoubleWord(entry + 4, length);
            index = unchecked((ushort)(index + 1));
            bus.WriteWord(ring + 154, index);
        }

        private void Notify(uint message)
        {
            var bus = machine.SystemBus;
            uint slot = bus.ReadWord(RemoteConfig + 2), next = (slot + 1) % 8;
            if(next == bus.ReadWord(RemoteConfig)) return;
            uint entry = RemoteConfig + 0x40 + slot * 12;
            bus.WriteDoubleWord(entry + 4, 0);
            bus.WriteDoubleWord(entry + 8, message);
            bus.WriteWord(RemoteConfig + 2, (ushort)next);
            signals |= 0x200;
        }

        private void Update()
        {
            AudioRx.Set((signals & 0x200) != 0); AudioDone.Set((signals & 0x40) != 0);
            CpRx.Set((signals & (1u << 15)) != 0); CpDone.Set((signals & (1u << 12)) != 0);
            ApRx.Set((signals & (1u << 21)) != 0); ApDone.Set((signals & (1u << 18)) != 0);
        }

        private const uint HostPointer = 0x20afffa0, RemoteConfig = 0x20af0000;
        private const uint Ring = 0x20af1000, Trace = 0x20af4000;
        private const uint NameService = 53, MediaEndpoint = 1024;
        private const uint PoolStart = 0x20aa0000, PoolEnd = 0x20af0000;
        private const uint FifoMagic = 0x55aa5a5a;
        private const ulong RecordName = 0x3263657261; // arec2, SMF four/eight-character code
        private readonly string runDirectory;
        private readonly LimitTimer recorder;
        private string captureFile;
        private long captureOffset;
        private bool micOpen;
        private readonly Dictionary<ulong, Tuple<uint,uint>> pools = new Dictionary<ulong, Tuple<uint,uint>>();
        private readonly Queue<Tuple<uint,byte[]>> responses = new Queue<Tuple<uint,byte[]>>();
        private readonly IMachine machine;
        private uint signals, resource;
        private ushort received, sent;
        private bool booted, advertised;
    }
}
