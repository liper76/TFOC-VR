#include <stdint.h>
#include <stddef.h>

// Canonical LZO1X-1 decompressor (exact match to Unreal Engine 3 miniLZO)
__declspec(dllexport) int __cdecl lzo1x_decomp(const uint8_t* in, int in_len, uint8_t* out, int out_cap)
{
    const uint8_t* ip = in;
    const uint8_t* const ip_end = in + in_len;
    uint8_t* op = out;
    uint8_t* const op_end = out + out_cap;
    const uint8_t* m_pos;
    size_t t;

    if (in_len <= 0) return 0;
    if (*ip > 17) {
        t = (size_t)(*ip++) - 17;
        if (t < 4) goto match_next;
        if (op + t > op_end) return -1;
        do *op++ = *ip++; while (--t > 0);
        goto first_literal_run;
    }

    for (;;) {
        t = *ip++;
        if (t >= 16) goto match;
        if (t == 0) {
            while (*ip == 0) { t += 255; ip++; }
            t += 15 + *ip++;
        }
        t += 3;
        if (op + t > op_end) return -1;
        do *op++ = *ip++; while (--t > 0);

    first_literal_run:
        t = *ip++;
        if (t >= 16) goto match;
        m_pos = op - (1 + 0x0800);
        m_pos -= t >> 2;
        m_pos -= (size_t)(*ip++) << 2;
        if (m_pos < out || op + 3 > op_end) return -2;
        *op++ = *m_pos++; *op++ = *m_pos++; *op++ = *m_pos++;
        goto match_done;

        for (;;) {
        match:
            if (t >= 64) {
                m_pos = op - 1;
                m_pos -= (t >> 2) & 7;
                m_pos -= (size_t)(*ip++) << 3;
                t = (t >> 5) - 1;
                goto copy_match;
            } else if (t >= 32) {
                t &= 31;
                if (t == 0) {
                    while (*ip == 0) { t += 255; ip++; }
                    t += 31 + *ip++;
                }
                m_pos = op - 1;
                m_pos -= (ip[0] >> 2) + ((size_t)ip[1] << 6);
                ip += 2;
            } else if (t >= 16) {
                m_pos = op;
                m_pos -= (t & 8) << 11;
                t &= 7;
                if (t == 0) {
                    while (*ip == 0) { t += 255; ip++; }
                    t += 7 + *ip++;
                }
                m_pos -= (ip[0] >> 2) + ((size_t)ip[1] << 6);
                ip += 2;
                if (m_pos == op) goto eof_found;
                m_pos -= 0x4000;
            } else {
                m_pos = op - 1;
                m_pos -= t >> 2;
                m_pos -= (size_t)(*ip++) << 2;
                if (m_pos < out || op + 2 > op_end) return -3;
                *op++ = *m_pos++; *op++ = *m_pos++;
                goto match_done;
            }
        copy_match:
            t += 2;
            if (m_pos < out || op + t > op_end) return -4;
            do *op++ = *m_pos++; while (--t > 0);

        match_done:
            t = ip[-2] & 3;
            if (t == 0) break;
        match_next:
            if (op + t > op_end) return -5;
            do *op++ = *ip++; while (--t > 0);
            t = *ip++;
        }
    }

eof_found:
    return (int)(op - out);
}
