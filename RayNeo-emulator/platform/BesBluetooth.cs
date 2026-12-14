using System;
using System.Collections.Generic;
using System.IO;
using System.Net.Sockets;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // H4 controller transport. The MCU owns its TX lists; the controller owns
    // its RX descriptor until the MCU acknowledges it through BT_CMU+0x54.
    public class BesBluetooth : IDoubleWordPeripheral, IKnownSize, IDisposable
    {
        public BesBluetooth(IMachine machine)
        {
            this.machine = machine;
            var path = Environment.GetEnvironmentVariable("RAYNEO_HCI_SOCKET");
            if(String.IsNullOrEmpty(path)) return;
            radio = new Socket(AddressFamily.Unix, SocketType.Stream, ProtocolType.Unspecified);
            radio.Connect(new UnixDomainSocketEndPoint(path));
            radio.SendTimeout = 1000;
            timer = new LimitTimer(machine.ClockSource, 1000, this, "virtual radio", limit: 5,
                                   workMode: WorkMode.Periodic, enabled: true, eventEnabled: true);
            timer.LimitReached += Pump;
        }
        public void Dispose() { radio?.Dispose(); }
        public long Size => 0x1008;
        public GPIO TxDone { get; } = new GPIO();
        public GPIO RxReady { get; } = new GPIO();
        public GPIO AuxTxDone { get; } = new GPIO();
        public GPIO CpTxDone { get; } = new GPIO();
        public GPIO CpAuxTxDone { get; } = new GPIO();
        public GPIO CpRxReady { get; } = new GPIO();

        public void Reset()
        {
            control = pending = 0; cpOwnsRadio = false; aclSlot = 0; aclLogged = false;
            Array.Clear(regs, 0, regs.Length);
            events.Clear();
            UpdateInterrupts();
        }

        public uint ReadDoubleWord(long offset) => offset >= 0x1000 ? control | pending : regs[offset / 4];

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 0x1000)
            {
                control |= value & 0xff00;
                for(int channel = 0; channel < 2; channel++)
                {
                    if((value & (0x10u << channel)) == 0) continue;
                    if(machine.SystemBus.TryGetCurrentCPU(out var cpu))
                        cpOwnsRadio = ReferenceEquals(cpu, machine["sysbus.apc1"]);
                    Consume(channel);
                    pending |= 1u << (28 + channel);
                }
            }
            else if(offset == 0x1004)
            {
                control &= ~(value & 0xff00);
                pending &= ~((value & 15) << 28);
            }
            else if(offset == 0x54 && (value & 0x40000) != 0)
            {
                pending &= ~(1u << 24);
                Publish();
            }
            else regs[offset / 4] = value;
            UpdateInterrupts();
        }

        private void UpdateInterrupts()
        {
            bool tx = (control & 0x1000) != 0 && (pending & (1u << 28)) != 0;
            bool aux = (control & 0x2000) != 0 && (pending & (1u << 29)) != 0;
            bool rx = (control & 0x100) != 0 && (pending & (1u << 24)) != 0;
            TxDone.Set(!cpOwnsRadio && tx); CpTxDone.Set(cpOwnsRadio && tx);
            AuxTxDone.Set(!cpOwnsRadio && aux); CpAuxTxDone.Set(cpOwnsRadio && aux);
            RxReady.Set(!cpOwnsRadio && rx); CpRxReady.Set(cpOwnsRadio && rx);
        }

        private void Consume(int channel)
        {
            var bus = machine.SystemBus;
            uint head = bus.ReadDoubleWord(Table + (uint)channel * 8 + 4);
            if(head == 0) return;
            uint desc = bus.ReadDoubleWord(head);
            var visited = new HashSet<uint>();
            while(desc != 0 && visited.Add(desc) && visited.Count <= 64)
            {
                uint length = bus.ReadDoubleWord(desc + 8);
                if(channel == 0 && length > 0 && length <= 4096)
                {
                    var packet = bus.ReadBytes(bus.ReadDoubleWord(desc + 12), (int)length);
                    HandleH4(packet);
                }
                desc = bus.ReadDoubleWord(desc);
            }
        }

        private void HandleH4(byte[] packet)
        {
            bool command = packet.Length >= 4 && packet[0] == 1 && packet.Length == 4 + packet[3];
            int opcode = command ? packet[1] | packet[2] << 8 : -1;
            if(radio != null && (!command || (opcode != 0x1001 && (opcode >> 10) != 0x3f)))
            {
                var framed = new byte[packet.Length + 2];
                framed[0] = (byte)packet.Length; framed[1] = (byte)(packet.Length >> 8);
                Array.Copy(packet, 0, framed, 2, packet.Length);
                for(int sent = 0; sent < framed.Length;)
                {
                    int n = radio.Send(framed, sent, framed.Length - sent, SocketFlags.None);
                    if(n == 0) throw new IOException("Virtual radio disconnected during send");
                    sent += n;
                }
                return;
            }
            if(!command) return;
            this.Log(LogLevel.Info, "HCI command 0x{0:X4}, {1} parameter bytes", opcode, packet[3]);
            byte[] result;
            switch(opcode)
            {
                case 0x0c03: result = new byte[] { 0 }; break; // HCI Reset
                case 0xfc77: result = new byte[] { 0 }; break; // controller awake
                case 0x1001: result = new byte[] { 0, 12, 0x81, 0x34, 12, 0xd9, 0x02, 1, 0 }; break;
                default: result = new byte[] { 1 }; break; // Unknown HCI Command
            }
            var response = new byte[result.Length + 6];
            response[0] = 4; response[1] = 0x0e; response[2] = (byte)(result.Length + 3);
            response[3] = 1; response[4] = packet[1]; response[5] = packet[2];
            Array.Copy(result, 0, response, 6, result.Length);
            events.Enqueue(response);
            Publish();
        }

        private void Pump()
        {
            if(!radio.Poll(0, SelectMode.SelectRead)) return;
            int got = radio.Receive(chunk);
            if(got == 0)
            {
                timer.Enabled = false;
                this.Log(LogLevel.Error, "Virtual phone transport closed");
                return;
            }
            for(int i = 0; i < got; i++) incoming.Add(chunk[i]);
            int offset = 0;
            while(incoming.Count - offset >= 2)
            {
                int length = incoming[offset] | incoming[offset + 1] << 8;
                if(length < 1 || length > 8192) throw new IOException("Invalid virtual radio packet length");
                if(incoming.Count - offset - 2 < length) break;
                events.Enqueue(incoming.GetRange(offset + 2, length).ToArray());
                offset += length + 2;
            }
            incoming.RemoveRange(0, offset);
            Publish();
            UpdateInterrupts();
        }

        private void Publish()
        {
            if((pending & (1u << 24)) != 0 || events.Count == 0) return;
            var packet = events.Dequeue();
            var bus = machine.SystemBus;
            uint data = EventBuffer;
            if(packet[0] == 2)
            {
                // BTC 0x60437c7c, 0x604772d4 and 0x60483028. H4 starts three bytes
                // into an LE RX slot. Larger classic packets fit the BR/EDR RX pool.
                if(packet.Length <= 0x108 - 3)
                {
                    data = LeAclBuffer + aclSlot * 0x108;
                    aclSlot = (aclSlot + 1) % 10;
                }
                else if(packet.Length <= 0x404 - 1) data = BrAclBuffer;
                else throw new IOException("Virtual radio ACL packet exceeds the BES RX pools");
            }
            // The running controller's mode 0 publishes one complete H4 packet
            // with next = 0 and holds the slot until the AP acknowledges it.
            bus.WriteBytes(packet, data);
            bus.WriteDoubleWord(Descriptor, 0);
            bus.WriteDoubleWord(Descriptor + 4, 0);
            bus.WriteDoubleWord(Descriptor + 8, (uint)packet.Length);
            bus.WriteDoubleWord(Descriptor + 12, data);
            bus.WriteDoubleWord(Table, Descriptor);
            pending |= 1u << 24;
            if(packet[0] == 2 && !aclLogged)
            {
                this.Log(LogLevel.Info, "HCI RX ACL descriptor 0x{0:X8}, type 0, next 0, data 0x{1:X8}, length {2}",
                         Descriptor, data, packet.Length);
                aclLogged = true;
            }
        }

        private const uint Table = 0x68004000, Descriptor = 0x6800b204, EventBuffer = 0x68016014;
        private const uint LeAclBuffer = 0x6d0349ef, BrAclBuffer = 0x6d0309c9;
        private readonly IMachine machine;
        private readonly LimitTimer timer;
        private readonly Socket radio;
        private readonly byte[] chunk = new byte[8192];
        private readonly List<byte> incoming = new List<byte>();
        private readonly uint[] regs = new uint[1024];
        private readonly Queue<byte[]> events = new Queue<byte[]>();
        private uint control, pending, aclSlot;
        private bool cpOwnsRadio, aclLogged;
    }
}
