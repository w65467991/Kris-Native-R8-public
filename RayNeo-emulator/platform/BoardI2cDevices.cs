using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.I2C
{
    // An unpopulated address NACKs. Upstream DW I2C leaves an outstanding
    // read pending indefinitely, preventing all later probes on that bus.
    public class BesI2c : DesignWare_APB_I2C, IDoubleWordPeripheral
    {
        public BesI2c(IMachine machine, IGPIOReceiver dma = null) : base(machine, dma: dma) { }
        public new void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 0x10 && (base.ReadDoubleWord(0x6c) & 1) != 0
                && !TryGetByAddress((int)(base.ReadDoubleWord(4) & 0x3ff), out var _))
            {
                addressNack = true;
                base.WriteDoubleWord(0x6c, 3); // flush TX and set TX_ABRT
                return;
            }
            base.WriteDoubleWord(offset, value);
        }
        public new uint ReadDoubleWord(long offset)
        {
            if(offset == 0x80 && addressNack) return 1; // ABRT_7B_ADDR_NOACK
            if(offset == 0x40 || offset == 0x54) addressNack = false;
            return base.ReadDoubleWord(offset);
        }
        public override void Reset() { base.Reset(); addressNack = false; }
        private bool addressNack;
    }

    // The battery's register index addresses 16-bit LE words, unlike the
    // LED driver's byte-addressed registers. Repeated-start retains the index.
    public class BoardI2cRegisters : II2CPeripheral
    {
        public BoardI2cRegisters(bool fuelGauge = false, byte id = 0)
        {
            this.fuelGauge = fuelGauge;
            this.id = id;
            Reset();
        }
        public void Reset()
        {
            Array.Clear(data, 0, data.Length);
            cursor = 0;
            if(!fuelGauge) { data[0] = id; return; }
            SetWord(0x06, 82 << 8); // RepSOC
            SetWord(0x08, 25 << 8); // temperature, degrees C
            SetWord(0x09, 51200); SetWord(0x1a, 51200); // 4 V, 78.125 uV/LSB
            SetWord(0xdb, 3200); // pack voltage, 1.25 mV/LSB
        }
        private void SetWord(int register, ushort value)
        {
            data[register * 2] = (byte)value;
            data[register * 2 + 1] = (byte)(value >> 8);
        }
        public void Write(byte[] bytes)
        {
            if(bytes.Length == 0) return;
            cursor = bytes[0] * (fuelGauge ? 2 : 1);
            for(int i = 1; i < bytes.Length; i++) { data[cursor] = bytes[i]; Next(); }
        }
        public byte[] Read(int count = 1)
        {
            var result = new byte[count];
            for(int i = 0; i < count; i++) { result[i] = data[cursor]; Next(); }
            return result;
        }
        public void FinishTransmission() { }
        private void Next() { cursor = (cursor + 1) % (fuelGauge ? 512 : 256); }
        private readonly bool fuelGauge;
        private readonly byte id;
        private readonly byte[] data = new byte[512];
        private int cursor;
    }
}
