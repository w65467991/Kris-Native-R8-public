using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // GC Nano command front end for the firmware's bitmap and glyph surfaces. Unsupported
    // drawing operations raise the command error IRQ rather than invent pixels.
    public class BesGpu : IDoubleWordPeripheral, IKnownSize
    {
        public BesGpu(IMachine machine) { this.machine = machine; }
        public long Size => 0x1000;
        public GPIO IRQ { get; } = new GPIO();
        public void Reset() { Array.Clear(reg, 0, reg.Length); Array.Clear(state, 0, state.Length); IRQ.Unset(); }
        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 4: return 0x7fffffff;
                case 0x10: uint flags = reg[4]; reg[4] = 0; IRQ.Unset(); return flags;
                case 0x20: return 0x265;
                case 0x24: return 0x2002;
                case 0x30: return 0x420;
                default: return reg[offset / 4];
            }
        }
        public void WriteDoubleWord(long offset, uint value)
        {
            reg[offset / 4] = value;
            if(offset == 0x504 && !Execute(reg[0x500 / 4], value)) reg[4] |= 1u << 30;
            IRQ.Set((reg[4] & reg[5]) != 0);
        }
        private bool Execute(uint address, uint units)
        {
            if(units > 0x20000) return false;
            var bus = machine.SystemBus;
            ulong pos = address, end = pos + units * 8;
            while(pos + 8 <= end)
            {
                uint op = bus.ReadDoubleWord(pos);
                switch(op >> 28)
                {
                    case 0: reg[4] |= 1u << (int)(op & 31); return true;
                    case 1: case 2: case 8: pos += 8; break;
                    case 3:
                        uint n = (op >> 16) & 0xfff;
                        if(pos + 4 + n * 4 > end) return false;
                        for(uint i = 0; i < n; i++)
                        {
                            uint idx = (op & 0xffff) + i - 0xa00;
                            if(idx < state.Length) state[idx] = bus.ReadDoubleWord(pos + 4 + i * 4);
                        }
                        pos += ((n + 2) & ~1u) * 4;
                        break;
                    case 4:
                        uint bytes = (op & 0xfffffff) * 8;
                        pos += 8;
                        if(bytes < 8 || pos + bytes > end || !Rectangle(bus.ReadDoubleWord(pos), bus.ReadDoubleWord(pos + 4))) return false;
                        pos += bytes;
                        break;
                    default: this.Log(LogLevel.Warning, "Unsupported GPU instruction 0x{0:X8}", op); return false;
                }
            }
            return true;
        }
        private bool Rectangle(uint origin, uint extent)
        {
            uint format = state[0x10] & 15, op = state[0] & 7;
            if((format != 0 && format != 6 && format != 1) || (op != 4 && op != 1) || (state[0x34] & (1u << 24)) != 0)
            {
                this.Log(LogLevel.Warning, "Unsupported GPU draw 0x{0:X} format {1}", state[0], format);
                return false;
            }
            int x = (short)origin, y = (short)(origin >> 16);
            int width = Math.Min((int)(extent & 0xffff) + x, (int)(state[0x13] & 0xffff)) - Math.Max(x, 0);
            int rows = Math.Min((int)(extent >> 16) + y, (int)(state[0x13] >> 16)) - Math.Max(y, 0);
            x = Math.Max(x, 0); y = Math.Max(y, 0);
            if(width <= 0 || rows <= 0) return true;
            int pixelSize = format == 1 ? 2 : 1;
            if(width > 4096 || rows > 4096 || (width + x) * pixelSize > state[0x12]) return false;
            uint c = state[2];
            if(format == 1) return Draw565(x, y, width, rows, c, op == 4);
            if(op == 1 && (state[0] & 0x7f00) != 0) return false;
            byte color = format == 0 ? (byte)(c >> 24) : (byte)(((c & 255) * 77 + (c >> 8 & 255) * 150 + (c >> 16 & 255) * 29) >> 8);
            var row = new byte[width]; Array.Fill(row, color);
            for(int j = 0; j < rows; j++) machine.SystemBus.WriteBytes(row, state[0x11] + (uint)(y + j) * state[0x12] + (uint)x);
            return true;
        }

        private static int Expand(int v, int maximum) => (v * 255 + maximum / 2) / maximum;
        private float Coefficient(int i) => BitConverter.Int32BitsToSingle((int)state[i]);

        // The launcher draws to RGB565; its monochrome font masks use the
        // image unit's normalized coordinates and multiply/source-over mode.
        private bool Draw565(int x, int y, int width, int height, uint color, bool clear)
        {
            uint mode = clear ? 0 : (state[0] >> 12) & 7, blend = clear ? 0 : (state[0] >> 8) & 15;
            uint sourceFormat = state[0x25] & 15, config = state[0x25];
            int sw = (int)(state[0x2f] & 0xffff), sh = (int)(state[0x2f] >> 16);
            int sx = (int)(state[0x2d] & 0xffff), sy = (int)(state[0x2d] >> 16);
            int pitch = (int)(state[0x2b] & 0xffffff);
            int indexMode = (int)(config >> 9) & 7;
            int bits = sourceFormat == 1 ? 4 : sourceFormat <= 2 ? 8 : sourceFormat == 5 ? 16 :
                       sourceFormat == 6 || sourceFormat == 7 ? 32 : 0;
            if(indexMode >= 1 && indexMode <= 4) bits = 1 << (indexMode - 1);
            if(mode > 3 || blend > 1 || (mode != 0 && (bits == 0 || indexMode > 4 ||
                sw <= 0 || sh <= 0 || sw > 4096 || sh > 4096 || ((sx + sw) * bits + 7) / 8 > pitch)))
            {
                this.Log(LogLevel.Warning, "Unsupported RGB565 image control=0x{0:X}, source=0x{1:X}", state[0], config);
                return false;
            }
            bool blueLow = (state[0x10] & 0x20) == 0;
            if(mode == 0 && (blend == 0 || (color >> 24) == 255))
            {
                int red = (byte)color, green = (byte)(color >> 8), blue = (byte)(color >> 16);
                if(!blueLow) (red, blue) = (blue, red);
                ushort pixel = (ushort)(((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3));
                int rowBytes = width * 2;
                uint stride = state[0x12], destination = state[0x11] + (uint)y * stride + (uint)x * 2;
                int lines = rowBytes == stride ? Math.Min(height, Math.Max(1, 65536 / rowBytes)) : 1;
                var block = new byte[lines * rowBytes];
                if(pixel != 0)
                {
                    for(int i = 0; i < block.Length; i += 2) { block[i] = (byte)pixel; block[i+1] = (byte)(pixel >> 8); }
                }
                for(int j = 0; j < height; j += lines)
                    machine.SystemBus.WriteBytes(block, destination + (uint)j * stride, 0, Math.Min(lines, height - j) * rowBytes);
                return true;
            }
            var sourceRows = new System.Collections.Generic.Dictionary<int, byte[]>();
            float u0 = Coefficient(0x18), v0 = Coefficient(0x19), w0 = Coefficient(0x1a);
            float ux = Coefficient(0x1c), vx = Coefficient(0x1d), wx = Coefficient(0x1e);
            float uy = Coefficient(0x20), vy = Coefficient(0x21), wy = Coefficient(0x22);
            for(int j = y; j < y + height; j++)
            {
                uint dst = state[0x11] + (uint)j * state[0x12] + (uint)x * 2;
                var row = blend == 1 ? machine.SystemBus.ReadBytes(dst, width * 2) : new byte[width * 2];
                for(int i = x; i < x + width; i++)
                {
                    int a = (byte)(color >> 24), r = (byte)color, g = (byte)(color >> 8), b = (byte)(color >> 16);
                    if(mode != 0)
                    {
                        float w = w0 + i * wx + j * wy;
                        int u = (int)Math.Floor((u0 + i * ux + j * uy) * sw / w);
                        int v = (int)Math.Floor((v0 + i * vx + j * vy) * sh / w);
                        if((config & 0x3000) == 0x1000) { u = Math.Clamp(u, 0, sw - 1); v = Math.Clamp(v, 0, sh - 1); }
                        if((uint)u >= sw || (uint)v >= sh) { a = r = g = b = 0; }
                        else
                        {
                            u += sx;
                            if(!sourceRows.TryGetValue(v, out var src))
                            {
                                src = machine.SystemBus.ReadBytes(state[0x29] + (uint)((v + sy) * pitch), ((sx + sw) * bits + 7) / 8);
                                sourceRows.Add(v, src);
                            }
                            int alpha = 255, sr = 255, sg = 255, sb = 255;
                            if(indexMode != 0)
                            {
                                int bit = u * bits;
                                int index = src[bit / 8] >> (8 - bits - bit % 8) & ((1 << bits) - 1);
                                int clut = bits == 1 ? 0x98 : bits == 2 ? 0x9c : bits == 4 ? 0xa0 : 0x100;
                                uint argb = state[clut + index];
                                alpha = (byte)(argb >> 24); sr = (byte)(argb >> 16); sg = (byte)(argb >> 8); sb = (byte)argb;
                            }
                            else if(bits == 32)
                            {
                                bool alphaFirst = (config & 0x10) != 0;
                                int pixel = 4 * u, rgb = pixel + (alphaFirst ? 1 : 0);
                                sb = src[rgb]; sg = src[rgb + 1]; sr = src[rgb + 2];
                                if((config & 0x20) != 0) (sr, sb) = (sb, sr);
                                if(sourceFormat == 7) alpha = src[pixel + (alphaFirst ? 0 : 3)];
                                // Blend below expects straight RGB; bit 24 selects
                                // input that the producer already premultiplied.
                                if((config & 0x1000000) != 0 && alpha > 0 && alpha < 255)
                                {
                                    sr = Math.Min(255, sr * 255 / alpha);
                                    sg = Math.Min(255, sg * 255 / alpha);
                                    sb = Math.Min(255, sb * 255 / alpha);
                                }
                            }
                            else if(bits == 16)
                            {
                                int p = src[u*2] | src[u*2+1] << 8;
                                sr = Expand(p >> 11, 31); sg = Expand(p >> 5 & 63, 63); sb = Expand(p & 31, 31);
                                if((config & 0x20) != 0) (sr,sb) = (sb,sr);
                            }
                            else if(sourceFormat == 0) sr = sg = sb = src[u];
                            else alpha = bits == 4 ? ((src[u/2] >> ((1 - (u & 1)) * 4)) & 15) * 17 : src[u];
                            if(mode == 1) { r = sr; g = sg; b = sb; a = alpha; }
                            else { a = a * alpha / 255; if(mode == 2) { r = r*sr/255; g = g*sg/255; b = b*sb/255; } }
                        }
                    }
                    int k = (i - x) * 2;
                    if(!blueLow) (r,b) = (b,r);
                    if(blend == 1)
                    {
                        int p = row[k] | row[k+1] << 8;
                        r = (r*a + Expand(p>>11,31)*(255-a)+127)/255;
                        g = (g*a + Expand(p>>5 & 63,63)*(255-a)+127)/255;
                        b = (b*a + Expand(p & 31,31)*(255-a)+127)/255;
                    }
                    int result = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
                    row[k] = (byte)result; row[k+1] = (byte)(result >> 8);
                }
                machine.SystemBus.WriteBytes(row, dst);
            }
            return true;
        }
        private readonly IMachine machine;
        private readonly uint[] reg = new uint[1024], state = new uint[512];
    }
}
