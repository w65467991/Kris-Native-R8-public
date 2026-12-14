using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // The AP HAL sends one 32-bit analog-register transaction at a time.
    // This models the chip ID probe, the PMU's early calibration path and
    // the PMU calendar RTC.
    public class BesInternalSpi : IDoubleWordPeripheral, IKnownSize
    {
        // pmuMetal: bits 0-3 of the PMU's register 0, its metal revision. The owner's glasses have 0: image 201 read register 0 =
        // 0x18F0 there (2026-12-10). read_hw_metal_id 0x101912C0 takes the metal from these bits, or from fuse 0x15 if they are 0;
        // the "metal version 1" that firmware 108 reported (pmu_get_metal_id 0x10192778) is that derived value, not the register.
        public BesInternalSpi(IMachine machine, int pmuMetal = 0)
        {
            this.machine = machine;
            this.pmuMetal = pmuMetal & 15;
            calendar = new PmuCalendar(machine, this);
            Reset();
        }

        public long Size => 0x1000;

        // The calendar is battery-backed: a reset leaves it running.
        public void Reset()
        {
            Array.Clear(controller, 0, controller.Length);
            Array.Clear(slaves, 0, slaves.Length);
            slaves[7, 0] = 0x1700;
            slaves[0, 0] = (ushort)(0x18f0 | pmuMetal);
            slaves[0, 1] = 0x0650;
            slaves[5, 0x51] = 0x50;
            Array.Clear(pages, 0, pages.Length);
            received = false;
            response = 0;
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0x08:
                    received = false;
                    return response;
                case 0x0c: // TX empty, TX not full, optionally RX not empty
                    return received ? 7u : 3u;
                default:
                    return controller[offset / 4];
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset != 0x08)
            {
                controller[offset / 4] = value;
                return;
            }
            int select = (int)((controller[1] >> 7) & 15);
            int register = (int)((value >> 18) & 0x3ff);
            bool read = (value & (1u << 28)) != 0;
            // Registers above 0x3ff: a write of 0xA000 | page << 4 to register 0 selects the page for what follows,
            // until 0xA000 (hal_analogif_reg_read 0x106c1c, _write 0x106d30).
            if(!read && register == 0 && (value >> 2 & 0xff8f) == 0xa000)
            {
                pages[select] = (int)(value >> 6 & 3);
                received = true;
                response = 0;
                return;
            }
            register |= pages[select] << 10;
            if(read)
            {
                bool rtc = select == PmuSelect && register >= RtcValue && register < RtcValue + 4;
                response = (uint)(rtc ? calendar.Read(register - RtcValue) : slaves[select, register]) << 2;
            }
            else
            {
                ushort data = (ushort)(value >> 2);
                if(select == 0 && register == 0x4f && (data & 0x8000) != 0)
                    data = (ushort)((data & ~0xc0) | 0x40);
                if(select == PmuSelect && register == RtcControl && (data & RtcLoad) != 0)
                {
                    calendar.Load(slaves[select, RtcLoadRegisters], slaves[select, RtcLoadRegisters + 1],
                                  slaves[select, RtcLoadRegisters + 2], slaves[select, RtcLoadRegisters + 3]);
                    data &= unchecked((ushort)~RtcLoad);
                }
                // pmu_sys_ctrl(1) (recovery 0x10e3d0) ends a shutdown by writing PMU register 0x4F with
                // bit 0 set 100 times and calls it failed if the code still runs after that.
                if(select == PmuSelect && register == 0x4f && (data & 1) != 0 && ++powerOff == 50) BoardPower.Stop(machine, "power-off:pmu");
                // Key-hold reset: pmu_power_key_hw_reset_enable writes 0x7FFE to 0x10A and the time to 0x10C.
                if(select == PmuSelect && (register == 0x10a || register == 0x10c) && slaves[select, register] != data)
                    BoardPower.Log(machine, $"pmu {register:x} {slaves[select, register]:x4} -> {data:x4}");
                // Register 0 of these slaves reads as the chip ID whatever was written. The recovery writes the key
                // 0x5FEE there and then starts the AP, whose hal_analogif_open (1.0.4.12, 0x10196158) still wants
                // the ID 0x170x / 0x18Fx and otherwise loops for ever at 0x101963d2.
                if(register != 0 || (select != 0 && select != 7)) slaves[select, register] = data;
                response = 0;
            }
            received = true;
        }

        // PMU calendar RTC, as pmu_rtc_calendar_set/get drive it for this PMU
        // (type 6 at 0x2010731a; 0x20107319 clear, so the year is read at 0x180).
        // Load registers, BCD, written read-modify-write by the firmware:
        //   0x179 minute [14:12 tens, 11:8 units], second [6:4 tens, 3:0 units]
        //   0x17a hour [5:4 tens, 3:0 units]
        //   0x17b weekday 1..7 [15:13], month [12 tens, 11:8 units], day [5:4 tens, 3:0 units]
        //   0x17c year - 2000 [7:4 tens, 3:0 units]
        // Setting bit 0 of 0x178 copies them into the running calendar. It is
        // a self-clearing strobe: the firmware sets it read-modify-write, waits
        // 100 us and never clears it. 0x17d..0x180 read the running calendar
        // in the 0x179..0x17c layout; it advances with virtual time.
        private const int PmuSelect = 0;
        private const int RtcControl = 0x178;
        private const ushort RtcLoad = 1;
        private const int RtcLoadRegisters = 0x179;
        private const int RtcValue = 0x17d;

        private sealed class PmuCalendar
        {
            public PmuCalendar(IMachine machine, IEmulationElement owner)
            {
                this.machine = machine;
                this.owner = owner;
                // A battery-backed RTC that kept time: the host's UTC now.
                var now = DateTime.UtcNow;
                loaded = new DateTime(now.Ticks - now.Ticks % TimeSpan.TicksPerSecond, DateTimeKind.Utc);
                weekday = IsoWeekday(loaded);
                loadedAt = VirtualNanoseconds() - now.Ticks % TimeSpan.TicksPerSecond * 100;
            }

            public void Load(ushort minuteSecond, ushort hour, ushort date, ushort year)
            {
                int y = 2000 + Bcd(year >> 4 & 15, year), mo = Bcd(date >> 12 & 1, date >> 8), d = Bcd(date >> 4 & 3, date);
                int h = Bcd(hour >> 4 & 3, hour), mi = Bcd(minuteSecond >> 12 & 7, minuteSecond >> 8), s = Bcd(minuteSecond >> 4 & 7, minuteSecond);
                if(mo < 1 || mo > 12 || d < 1 || d > DateTime.DaysInMonth(y, mo) || h > 23 || mi > 59 || s > 59)
                {
                    owner.Log(LogLevel.Warning, "PMU RTC: ignoring invalid calendar load {0:X4} {1:X4} {2:X4} {3:X4}", year, date, hour, minuteSecond);
                    return;
                }
                loaded = new DateTime(y, mo, d, h, mi, s, DateTimeKind.Utc);
                weekday = date >> 13;
                loadedAt = VirtualNanoseconds();
                owner.Log(LogLevel.Debug, "PMU RTC: loaded {0:yyyy-MM-dd HH:mm:ss} weekday {1}", loaded, weekday);
            }

            public ushort Read(int index)
            {
                long elapsed = VirtualNanoseconds() - loadedAt;
                var now = loaded.AddSeconds(Math.Max(0, elapsed) / 1000000000);
                switch(index)
                {
                    case 0: return (ushort)(now.Minute / 10 << 12 | now.Minute % 10 << 8 | now.Second / 10 << 4 | now.Second % 10);
                    case 1: return (ushort)(now.Hour / 10 << 4 | now.Hour % 10);
                    case 2:
                        // The weekday counter steps at each midnight, independent of the date.
                        int days = (int)((now.Date - loaded.Date).TotalDays % 7);
                        int w = weekday == 0 ? 0 : (weekday - 1 + days) % 7 + 1;
                        return (ushort)(w << 13 | now.Month / 10 << 12 | now.Month % 10 << 8 | now.Day / 10 << 4 | now.Day % 10);
                    default: return (ushort)(now.Year % 100 / 10 << 4 | now.Year % 10);
                }
            }

            private long VirtualNanoseconds()
            {
                if(machine.SystemBus.TryGetCurrentCPU(out var cpu)) cpu.SyncTime();
                return (long)machine.ClockSource.CurrentValue.TotalNanoseconds;
            }

            private static int Bcd(int tens, int units) => tens * 10 + (units & 15);
            private static int IsoWeekday(DateTime day) => day.DayOfWeek == DayOfWeek.Sunday ? 7 : (int)day.DayOfWeek;

            private readonly IMachine machine;
            private readonly IEmulationElement owner;
            private DateTime loaded;
            private int weekday;
            private long loadedAt;
        }

        private readonly IMachine machine;
        private int powerOff;
        private readonly PmuCalendar calendar;
        private readonly uint[] controller = new uint[0x1000 / 4];
        private readonly ushort[,] slaves = new ushort[16, 4096];
        private readonly int pmuMetal;
        private readonly int[] pages = new int[16];
        private bool received;
        private uint response;
    }
}
