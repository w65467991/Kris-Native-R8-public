using Antmicro.Renode.Core;
using Antmicro.Renode.Logging.Profiling;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.CPU;
using Antmicro.Renode.Peripherals.Miscellaneous;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public sealed class BthFirstRungAudit : IDoubleWordPeripheral, IKnownSize
    {
        public BthFirstRungAudit(IMachine machine, CortexM cpu, BesClockUnit aon, bool publishTable = false)
        {
            bus = machine.SystemBus;
            this.publishTable = publishTable;
            // The CMU model mirrors SET into CLR reads. Stock reset-set
            // tests CLR for reset_n. Leave the SET read and write semantics
            // used for verification in firmware intact.
            machine.SystemBus.SetHookAfterPeripheralRead<uint>(aon,
                (value, offset) => offset == 0xcc ? value ^ 0x300u : value, null);
            aon.Bth = null;     // Only the AP runs in this test.
            cpu.SetHookAtMemoryAccess(Access);
            Flush();
        }

        public long Size => 0x1000;

        public void Flush()
        {
            string path = System.IO.Path.Combine(System.Environment.GetEnvironmentVariable("RAYNEO_RUN"), "d5-counts.txt");
            System.IO.File.WriteAllText(path, $"{phase} {reads[0]} {reads[1]} {reads[2]} {stores[0]} {stores[1]} {stores[2]} {releases} {stops}");
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0: return (uint)phase;
                case 4: return reads[0];
                case 8: return reads[1];
                case 12: return reads[2];
                case 16: return stores[0];
                case 20: return stores[1];
                case 24: return stores[2];
                case 28: return releases;
                case 32: return stops;
                default: return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value) { }

        public void Reset()
        {
            phase = 0;
            awaitingReset = published = false;
            releases = stops = 0;
            System.Array.Clear(reads, 0, reads.Length);
            System.Array.Clear(stores, 0, stores.Length);
        }

        private void Access(ulong pc, MemoryOperation operation, ulong virtualAddress, ulong address, uint width, ulong value)
        {
            bool write = operation == MemoryOperation.MemoryIOWrite || operation == MemoryOperation.MemoryWrite;
            bool read = operation == MemoryOperation.MemoryIORead || operation == MemoryOperation.MemoryRead;
            if(read && address >= 0x28000000 && address < 0x28400000) reads[phase]++;
            if(write && address >= 0x50140000 && address < 0x50148000)
            {
                stores[phase]++;
                Flush();
            }
            if(write && address == 0x400800cc && (value & 0x200) != 0)
            {
                releases++;
                phase = 1;
                awaitingReset = false;
            }
            if(write && phase == 1 && publishTable && !published && address == 0x40000098 && value == 0x10000)
            {
                // Part 8 §3. Ring 0's seed notify ID is zero. OpenAMP
                // must assign distinct IDs before setting DRIVER_OK.
                bus.WriteDoubleWord(0x23c001b8, 8);
                bus.WriteDoubleWord(0x23c001bc, 16);
                bus.WriteDoubleWord(0x23c001c4, uint.MaxValue);
                bus.WriteDoubleWord(0x23c001e0, 1024);
                bus.WriteDoubleWord(0x23c001b4, 0x23014be0);
                published = true;
            }
            if(write && phase == 1 && address == 0x400800c8 && (value & 0x1300) == 0x1300)
                awaitingReset = true;
            if(read && awaitingReset && address == 0x400800c8 && (value & 0x300) == 0x300)
            {
                stops++;
                phase = 2;
                awaitingReset = false;
            }
        }

        private readonly IBusController bus;
        private readonly bool publishTable;
        private bool published;
        private readonly uint[] reads = new uint[3], stores = new uint[3];
        private uint releases, stops;
        private int phase;
        private bool awaitingReset;
    }
}
