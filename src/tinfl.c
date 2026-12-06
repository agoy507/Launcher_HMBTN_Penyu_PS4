#include "launcher/tinfl.h"

#include <string.h>

static uint32_t g_crc32_table[256];
static bool g_crc32_ready = false;

static void init_crc32_table(void)
{
    if (g_crc32_ready)
        return;
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (unsigned bit = 0; bit < 8u; ++bit) {
            if (c & 1u)
                c = 0xedb88320u ^ (c >> 1u);
            else
                c >>= 1u;
        }
        g_crc32_table[i] = c;
    }
    g_crc32_ready = true;
}

uint32_t hmbtn_crc32_update(uint32_t crc, const uint8_t *data, size_t size)
{
    init_crc32_table();
    uint32_t c = ~crc;
    for (size_t i = 0; i < size; ++i)
        c = g_crc32_table[(c ^ data[i]) & 0xffu] ^ (c >> 8u);
    return ~c;
}

uint32_t hmbtn_crc32(const uint8_t *data, size_t size)
{
    return hmbtn_crc32_update(0u, data, size);
}

uint32_t hmbtn_adler32(const uint8_t *data, size_t size)
{
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    size_t i = 0;
    while (i < size) {
        size_t chunk = size - i;
        if (chunk > 5552u)
            chunk = 5552u;
        for (size_t j = 0; j < chunk; ++j) {
            s1 += data[i + j];
            s2 += s1;
        }
        s1 %= 65521u;
        s2 %= 65521u;
        i += chunk;
    }
    return (s2 << 16u) | s1;
}

/* ---- RFC 1951 DEFLATE decoder ---- */

enum {
    MAX_BITS = 15,
    MAX_LITLEN_SYMS = 288,
    MAX_DIST_SYMS = 32,
    MAX_CLEN_SYMS = 19,
};

typedef struct {
    const uint8_t *src;
    size_t src_size;
    size_t pos;
    uint64_t bitbuf;
    unsigned bitcount;
} BitReader;

typedef struct {
    uint16_t count[MAX_BITS + 1];
    uint16_t symbol[MAX_LITLEN_SYMS];
} HuffTable;

static void br_fill(BitReader *br)
{
    while (br->bitcount <= 56u && br->pos < br->src_size) {
        br->bitbuf |= (uint64_t)br->src[br->pos++] << br->bitcount;
        br->bitcount += 8u;
    }
}

static bool br_read_bits(BitReader *br, unsigned n, uint32_t *out)
{
    if (n == 0u) {
        *out = 0u;
        return true;
    }
    br_fill(br);
    if (br->bitcount < n)
        return false;
    *out = (uint32_t)(br->bitbuf & ((UINT64_C(1) << n) - 1u));
    br->bitbuf >>= n;
    br->bitcount -= n;
    return true;
}

static void br_align_byte(BitReader *br)
{
    const unsigned drop = br->bitcount & 7u;
    br->bitbuf >>= drop;
    br->bitcount -= drop;
}

static bool br_read_aligned_bytes(BitReader *br, uint8_t *out, size_t n)
{
    br_align_byte(br);
    while (n > 0u && br->bitcount >= 8u) {
        *out++ = (uint8_t)(br->bitbuf & 0xffu);
        br->bitbuf >>= 8u;
        br->bitcount -= 8u;
        --n;
    }
    if (n > br->src_size - br->pos)
        return false;
    if (n > 0u) {
        memcpy(out, br->src + br->pos, n);
        br->pos += n;
    }
    return true;
}

static bool huff_build(HuffTable *table, const uint8_t *lengths, unsigned num_syms)
{
    uint16_t offs[MAX_BITS + 1];
    memset(table->count, 0, sizeof table->count);
    for (unsigned i = 0; i < num_syms; ++i) {
        if (lengths[i] > MAX_BITS)
            return false;
        ++table->count[lengths[i]];
    }
    if (table->count[0] == num_syms)
        return true;

    int left = 1;
    for (unsigned len = 1; len <= MAX_BITS; ++len) {
        left <<= 1;
        left -= (int)table->count[len];
        if (left < 0)
            return false;
    }

    offs[1] = 0;
    for (unsigned len = 1; len < MAX_BITS; ++len)
        offs[len + 1] = (uint16_t)(offs[len] + table->count[len]);

    for (unsigned sym = 0; sym < num_syms; ++sym) {
        const unsigned len = lengths[sym];
        if (len != 0u)
            table->symbol[offs[len]++] = (uint16_t)sym;
    }
    return true;
}

static bool huff_decode(BitReader *br, const HuffTable *table, unsigned *out_sym)
{
    int code = 0;
    int first = 0;
    int index = 0;
    for (unsigned len = 1; len <= MAX_BITS; ++len) {
        uint32_t bit = 0;
        if (!br_read_bits(br, 1u, &bit))
            return false;
        code |= (int)bit;
        const int count = (int)table->count[len];
        if (code - count < first) {
            *out_sym = table->symbol[index + (code - first)];
            return true;
        }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return false;
}

static void build_fixed_tables(HuffTable *litlen, HuffTable *dist)
{
    uint8_t lengths[MAX_LITLEN_SYMS];
    unsigned i = 0;
    for (; i < 144u; ++i) lengths[i] = 8u;
    for (; i < 256u; ++i) lengths[i] = 9u;
    for (; i < 280u; ++i) lengths[i] = 7u;
    for (; i < 288u; ++i) lengths[i] = 8u;
    huff_build(litlen, lengths, 288u);

    uint8_t dist_lengths[MAX_DIST_SYMS];
    for (i = 0; i < 32u; ++i) dist_lengths[i] = 5u;
    huff_build(dist, dist_lengths, 32u);
}

static bool build_dynamic_tables(BitReader *br, HuffTable *litlen, HuffTable *dist)
{
    static const uint8_t clen_order[MAX_CLEN_SYMS] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    uint32_t hlit = 0, hdist = 0, hclen = 0;
    if (!br_read_bits(br, 5u, &hlit) ||
        !br_read_bits(br, 5u, &hdist) ||
        !br_read_bits(br, 4u, &hclen))
        return false;
    const unsigned nlit = hlit + 257u;
    const unsigned ndist = hdist + 1u;
    const unsigned nclen = hclen + 4u;
    if (nlit > 286u || ndist > 30u || nclen > MAX_CLEN_SYMS)
        return false;

    uint8_t clen_lengths[MAX_CLEN_SYMS];
    memset(clen_lengths, 0, sizeof clen_lengths);
    for (unsigned i = 0; i < nclen; ++i) {
        uint32_t v = 0;
        if (!br_read_bits(br, 3u, &v))
            return false;
        clen_lengths[clen_order[i]] = (uint8_t)v;
    }

    HuffTable clen_table;
    if (!huff_build(&clen_table, clen_lengths, MAX_CLEN_SYMS))
        return false;

    uint8_t lengths[MAX_LITLEN_SYMS + MAX_DIST_SYMS];
    const unsigned total = nlit + ndist;
    unsigned idx = 0;
    while (idx < total) {
        unsigned sym = 0;
        if (!huff_decode(br, &clen_table, &sym))
            return false;
        if (sym < 16u) {
            lengths[idx++] = (uint8_t)sym;
        } else {
            uint8_t val = 0;
            uint32_t rep = 0;
            if (sym == 16u) {
                if (idx == 0u || !br_read_bits(br, 2u, &rep))
                    return false;
                val = lengths[idx - 1u];
                rep += 3u;
            } else if (sym == 17u) {
                if (!br_read_bits(br, 3u, &rep))
                    return false;
                rep += 3u;
            } else if (sym == 18u) {
                if (!br_read_bits(br, 7u, &rep))
                    return false;
                rep += 11u;
            } else {
                return false;
            }
            if (idx + rep > total)
                return false;
            memset(lengths + idx, val, rep);
            idx += rep;
        }
    }
    if (lengths[256] == 0u)
        return false;
    return huff_build(litlen, lengths, nlit) && huff_build(dist, lengths + nlit, ndist);
}

static bool inflate_codes(BitReader *br, const HuffTable *litlen, const HuffTable *dist,
                          uint8_t *dst, size_t dst_cap, size_t *out_pos)
{
    static const uint16_t len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t len_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static const uint8_t dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    size_t out = *out_pos;
    for (;;) {
        unsigned sym = 0;
        if (!huff_decode(br, litlen, &sym))
            return false;
        if (sym < 256u) {
            if (out >= dst_cap)
                return false;
            dst[out++] = (uint8_t)sym;
        } else if (sym == 256u) {
            *out_pos = out;
            return true;
        } else {
            const unsigned lidx = sym - 257u;
            if (lidx >= 29u)
                return false;
            uint32_t extra = 0;
            if (!br_read_bits(br, len_extra[lidx], &extra))
                return false;
            const size_t length = (size_t)len_base[lidx] + extra;

            unsigned dsym = 0;
            if (!huff_decode(br, dist, &dsym) || dsym >= 30u)
                return false;
            uint32_t dextra = 0;
            if (!br_read_bits(br, dist_extra[dsym], &dextra))
                return false;
            const size_t distance = (size_t)dist_base[dsym] + dextra;
            if (distance == 0u || distance > out || length > dst_cap - out)
                return false;

            for (size_t i = 0; i < length; ++i) {
                dst[out] = dst[out - distance];
                ++out;
            }
        }
    }
}

bool hmbtn_zlib_decompress(const uint8_t *src, size_t src_size,
                           uint8_t *dst, size_t expected_out_size)
{
    if (!src || src_size < 6u || (!dst && expected_out_size != 0u))
        return false;

    const uint8_t cmf = src[0];
    const uint8_t flg = src[1];
    if ((cmf & 0x0fu) != 8u || (cmf >> 4u) > 7u)
        return false;
    if ((((unsigned)cmf << 8u) + flg) % 31u != 0u)
        return false;
    if ((flg & 0x20u) != 0u) /* preset dictionary not used */
        return false;

    BitReader br = {
        .src = src + 2,
        .src_size = src_size - 6u,
        .pos = 0,
        .bitbuf = 0,
        .bitcount = 0,
    };

    size_t out_pos = 0;
    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br_read_bits(&br, 1u, &bfinal) || !br_read_bits(&br, 2u, &btype))
            return false;
        if (btype == 0u) {
            uint8_t hdr[4];
            if (!br_read_aligned_bytes(&br, hdr, 4u))
                return false;
            const uint16_t len = (uint16_t)((uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8u));
            const uint16_t nlen = (uint16_t)((uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8u));
            if ((uint16_t)(len ^ nlen) != 0xffffu)
                return false;
            if (len > expected_out_size - out_pos)
                return false;
            if (!br_read_aligned_bytes(&br, dst + out_pos, len))
                return false;
            out_pos += len;
        } else if (btype == 1u) {
            HuffTable litlen, dist;
            build_fixed_tables(&litlen, &dist);
            if (!inflate_codes(&br, &litlen, &dist, dst, expected_out_size, &out_pos))
                return false;
        } else if (btype == 2u) {
            HuffTable litlen, dist;
            if (!build_dynamic_tables(&br, &litlen, &dist))
                return false;
            if (!inflate_codes(&br, &litlen, &dist, dst, expected_out_size, &out_pos))
                return false;
        } else {
            return false;
        }
    } while (!bfinal);

    br_align_byte(&br);
    const size_t remaining_bytes = (br.src_size - br.pos) + (br.bitcount / 8u);
    if (remaining_bytes != 0u || out_pos != expected_out_size)
        return false;

    const uint8_t *trailer = src + src_size - 4u;
    const uint32_t expected_adler = ((uint32_t)trailer[0] << 24u) |
                                    ((uint32_t)trailer[1] << 16u) |
                                    ((uint32_t)trailer[2] << 8u) |
                                    (uint32_t)trailer[3];
    return hmbtn_adler32(dst, out_pos) == expected_adler;
}
