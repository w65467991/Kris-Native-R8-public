using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.CPU;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public enum CutMode { None, Before, Torn, After }

    // Recovery runs only. One Renode process is one boot: from the second-stage loader's first
    // instruction to a chip reset, a power cut or the time limit. This class ends the boot and
    // keeps a record of every flash erase / program, so that a power cut can be placed at an
    // exact flash operation and repeated.
    public static class BoardPower
    {
        public static bool Off { get; private set; }
        public static string Reason { get; private set; } = "";

        // "<region>:<erase|program>:<n>:<before|torn|after>", n counts from 1. Region "any" matches all.
        public static void SetCut(string spec)
        {
            var p = spec.Split(':');
            cutRegion = p[0]; cutKind = p[1]; cutNumber = int.Parse(p[2]);
            cutMode = (CutMode)Enum.Parse(typeof(CutMode), p[3], true);
        }

        public static void Stop(IMachine machine, string reason)
        {
            if(Off) return;
            Off = true; Reason = reason;
            Log(machine, "stop " + reason);
            foreach(var cpu in machine.SystemBus.GetCPUs().OfType<BaseCPU>()) cpu.IsHalted = true;
        }

        public static CutMode Begin(IMachine machine, string region, string kind, uint address, uint size)
        {
            Total++;
            string key = region + ":" + kind;
            counts.TryGetValue(key, out int n); counts[key] = ++n;
            if(run == null || run.Region != region)
            {
                Flush(machine);
                run = new Run { Region = region, First = Total, Low = address, Start = Now(machine) };
            }
            run.Last = Total; run.Low = Math.Min(run.Low, address); run.High = Math.Max(run.High, address + size);
            if(kind == "erase") run.Erases++; else run.Programs++;
            run.End = Now(machine);
            if(cutMode == CutMode.None || cutKind != kind || (cutRegion != region && cutRegion != "any")) return CutMode.None;
            int seen = cutRegion == "any" ? counts.Where(e => e.Key.EndsWith(":" + kind)).Sum(e => e.Value) : n;
            return seen == cutNumber ? cutMode : CutMode.None;
        }

        public static void Flush(IMachine machine)
        {
            if(run == null) return;
            Log(machine, $"flash {run.Region} ops {run.First}-{run.Last} erase {run.Erases} program {run.Programs} range 0x{run.Low:x}-0x{run.High:x} from {run.Start:F3} to {run.End:F3}");
            run = null;
        }

        public static void Log(IMachine machine, string line)
        {
            var dir = Environment.GetEnvironmentVariable("RAYNEO_RUN");
            if(dir == null) return;
            lock(counts) File.AppendAllText(Path.Combine(dir, "events.log"), $"{Now(machine):F3} {line}\n");
        }

        private static double Now(IMachine machine) => machine.ClockSource.CurrentValue.TotalNanoseconds / 1e9;

        public static int Total { get; private set; }
        private class Run { public string Region; public int First, Last, Erases, Programs; public uint Low, High; public double Start, End; }
        private static Run run;
        private static readonly Dictionary<string, int> counts = new Dictionary<string, int>();
        private static string cutRegion = "", cutKind = "";
        private static int cutNumber;
        private static CutMode cutMode = CutMode.None;
    }
}
