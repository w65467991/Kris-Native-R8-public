using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.I2C
{
    // The AP reads product ID 0x1b, then polls motion (bit 7 of 0x02)
    // and the high nibbles / X / Y bytes in that order: 0x12, 0x03, 0x04.
    public class MixoOts : II2CPeripheral
    {
        public MixoOts(IMachine machine) { this.machine = machine; Reset(); }

        public void Reset()
        {
            Array.Clear(registers, 0, registers.Length);
            registers[0] = 0x58; registers[1] = 0x5b; // Callisto 2X product/revision
            registers[0x1b] = 0xa1;
            pointer = 0;
            pending = sample = 0; sampled = false;
            Motion.Unset();
        }

        public void Rotate(int delta)
        {
            lock(registers)
            {
                pending = Math.Clamp(pending + delta, int.MinValue, int.MaxValue);
                Motion.Set(sampled || pending != 0);
            }
        }

        // The bench's crown up/down (lens-native bench/phone_shim.py since firmware 110, fecbe53): three reports 25 ms apart in virtual time, the
        // next turn 150 ms after the last report, so that the AP's 17 ms reader sees separate reports. The same as lens-native's emulator model.
        public void Turn(int first, int second, int third)
        {
            lock(registers)
            {
                turns.Enqueue((first, second, third));
                if(!turnScheduled) StartTurn();
            }
        }

        private void StartTurn()
        {
            lock(registers)
            {
                turnScheduled = turns.Count != 0;
                if(!turnScheduled) return;
                var turn = turns.Dequeue();
                Rotate(turn.first);
                if(turn.second != 0) machine.ScheduleAction(TimeInterval.FromMilliseconds(25), _ => Rotate(turn.second));
                if(turn.third != 0) machine.ScheduleAction(TimeInterval.FromMilliseconds(50), _ => Rotate(turn.third));
                ulong lastReport = turn.third != 0 ? 50u : turn.second != 0 ? 25u : 0u;
                machine.ScheduleAction(TimeInterval.FromMilliseconds(lastReport + 150), _ => StartTurn());
            }
        }

        public void Write(byte[] data)
        {
            if(data.Length == 0) return;
            pointer = data[0];
            for(int i = 1; i < data.Length; i++, pointer++)
            {
                if(pointer == 6 && (data[i] & 0x80) != 0) { Reset(); return; }
                if(pointer > 1 && pointer != 0x1b) registers[pointer] = data[i];
            }
        }

        public byte[] Read(int count = 1)
        {
            var result = new byte[count];
            lock(registers)
            for(int i = 0; i < count; i++, pointer++)
            {
                switch(pointer)
                {
                    case 2: result[i] = (byte)(sampled || pending != 0 ? 0x80 : 0); break;
                    case 0x12: case 3:
                        // The host can scroll between the high- and low-byte I²C reads.
                        if(!sampled)
                        {
                            sample = (int)Math.Clamp(pending, -2046L, 2046L);
                            pending -= sample; sampled = true;
                        }
                        result[i] = pointer == 3 ? (byte)sample : (byte)((sample >> 4) & 0xf0);
                        break;
                    case 4: sampled = false; Motion.Set(pending != 0); break;
                    default: result[i] = registers[pointer]; break;
                }
            }
            return result;
        }

        public void FinishTransmission() { }
        public GPIO Motion { get; } = new GPIO();
        private readonly byte[] registers = new byte[256];
        private byte pointer;
        private long pending;
        private int sample;
        private bool sampled;
        private readonly IMachine machine;
        private readonly Queue<(int first, int second, int third)> turns = new Queue<(int, int, int)>();
        private bool turnScheduled;
    }
}
