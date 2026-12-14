/* Orders, read by both programs: live SEED | fill SLOT SEED | ctl HEX (a message behind 0xA4) | tick MS | at MS (the held motion clock,
   then a picture). Printed: the glasses' answers, and for each "at" a CRC of what the eyes see. */
static unsigned grey(unsigned seed, int x, int y)       /* blocks of one grey, every eighth with noise */
{
    unsigned h = (unsigned)(x / 11) * 2654435761u ^ (unsigned)(y / 7) * 2654404608u ^ seed * 2246822519u;
    h ^= h >> 15;
    h *= 2246822519u;
    h ^= h >> 13;
    return (h & 7 ? h : (unsigned)(x * 7919 + y * 104729) * 2654435761u + seed) >> 28;
}

static unsigned crc(unsigned sum, unsigned value)
{
    sum ^= value;
    for (int bit = 0; bit < 8; bit++) sum = sum >> 1 ^ (sum & 1 ? 0xedb88320u : 0);
    return sum;
}

static unsigned bytes(const char *hex, unsigned char *out)
{
    unsigned n = 0, value;
    for (; hex[2 * n]; n++) { sscanf(hex + 2 * n, "%2x", &value); out[n] = (unsigned char)value; }
    return n;
}

static void answer(const char *hex, const unsigned char *r)
{
    printf("%s:", hex);
    for (int i = 1; i < 6; i++) printf("%02x", r[i]);
    printf("\n");
}
