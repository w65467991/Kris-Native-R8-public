using System;

namespace Antmicro.Renode.Peripherals.I2C
{
    // W1160 as the driver sees it: ID in 0x3e, bit 7 of 0x10 = reading ready, two 16-bit floats from 0x13.
    public class LightSensor : II2CPeripheral
    {
        public LightSensor() { Reset(); }
        public void Reset() { Array.Clear(data, 0, data.Length); data[0x3e] = 0xe6; pointer = 0; Counts(8850); }
        public void Counts(uint visible) // lux = visible * 0.0113
        {
            byte[] shift = { 20, 18, 16, 15, 14, 13, 12, 11, 10, 8, 6, 4, 3, 2, 1, 0 };
            int exponent = 15;
            while(exponent > 0 && visible >> shift[exponent] > 4095) exponent--;
            uint mantissa = visible >> shift[exponent];
            data[0x13] = data[0x15] = (byte)((uint)exponent << 4 | mantissa >> 8);
            data[0x14] = data[0x16] = (byte)mantissa;
        }
        public void Write(byte[] bytes)
        {
            if(bytes.Length == 0) return;
            pointer = bytes[0];
            for(int i = 1; i < bytes.Length; i++, pointer++) if(pointer != 0x3e) data[pointer] = bytes[i];
        }
        public byte[] Read(int count = 1)
        {
            var result = new byte[count];
            for(int i = 0; i < count; i++, pointer++) result[i] = pointer == 0x10 ? (byte)(data[0] == 2 ? 0x80 : 0) : data[pointer];
            return result;
        }
        public void FinishTransmission() { }
        private readonly byte[] data = new byte[256];
        private byte pointer;
    }
}
