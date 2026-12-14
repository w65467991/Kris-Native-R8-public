using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.UART
{
    // Stock PL011 marks DMACR as tag-only. The BES HAL reads back those bits
    // before starting a DMA channel; retain the actual configuration written.
    public class BesUart : PL011, IDoubleWordPeripheral
    {
        public BesUart(IMachine machine) : base(machine)
        {
            this.machine = machine;
            CharReceived += ObserveConsole;
        }
        public GPIO RxRequest { get; } = new GPIO();

        // The Wear menu supplies a binary sensor_cap sample to the stock uORB
        // device through NSH. Never write into an application or an unfinished
        // console command: submit only at the AP shell's own prompt.
        public void SetWorn(bool worn)
        {
            lastWear = desiredWear = worn;
            if(atPrompt) ScheduleWear();
        }
        public void RefreshWear() { if(lastWear.HasValue) SetWorn(lastWear.Value); }
        private void ObserveConsole(byte ch)
        {
            if(ch == Prompt[matched]) matched++;
            else matched = ch == Prompt[0] ? 1 : 0;
            if(ch == '\r' || ch == '\n') atPrompt = false;
            if(matched != Prompt.Length) return;
            matched = 0; atPrompt = true;
            if(desiredWear.HasValue) ScheduleWear();
        }
        private void ScheduleWear()
        {
            if(scheduled) return;
            scheduled = true;
            machine.ScheduleAction(TimeInterval.FromMilliseconds(100), _ =>
            {
                scheduled = false;
                if(!atPrompt || !desiredWear.HasValue) return;
                string command = "cat /data/.simulator/wear-" + (desiredWear.Value ? "1" : "0") + " > /dev/uorb/sensor_cap0\r";
                this.Log(LogLevel.Info, "Submitting wear sample to the stock console: worn={0}", desiredWear.Value);
                desiredWear = null; atPrompt = false;
                foreach(char c in command) WriteChar((byte)c);
            });
        }

        public override void Reset()
        {
            base.Reset();
            dmaControl = 0; timeout = false; generation++;
            matched = 0; atPrompt = scheduled = false; lastWear = desiredWear = null;
            RxRequest?.Unset();
        }

        public new uint ReadDoubleWord(long offset)
        {
            if(offset == 0x48) return dmaControl;
            uint value = base.ReadDoubleWord(offset);
            if(timeout && (offset == 0x3c || (offset == 0x40 && (base.ReadDoubleWord(0x38) & 0x40) != 0))) value |= 0x40;
            return value;
        }

        public new void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 0x48) dmaControl = value & 7;
            else base.WriteDoubleWord(offset, value);
            if(offset == 0x44 && (value & 0x40) != 0) { timeout = false; IRQ.Set(base.ReadDoubleWord(0x40) != 0); }
        }

        protected override void CharWritten()
        {
            base.CharWritten();
            atPrompt = false;
            if((dmaControl & 1) == 0 || Count == 0) return;
            RxRequest.Blink();
            uint token = ++generation;
            // The BES UART's RX timeout flushes a partially filled DMA buffer;
            // the stock console does not enable the normal RX FIFO interrupt.
            machine.ScheduleAction(TimeInterval.FromMicroseconds(300), _ =>
            {
                if(token != generation) return;
                timeout = true;
                if((base.ReadDoubleWord(0x38) & 0x40) != 0) IRQ.Set(true);
            });
        }

        private readonly IMachine machine;
        private uint dmaControl, generation;
        private bool timeout;
        private const string Prompt = "ap> ";
        private int matched;
        private bool scheduled, atPrompt;
        private bool? lastWear, desiredWear;
    }
}
