// A small raw-DEFLATE decoder (RFC 1951), after Mark Adler's puff.c.
// Used for the NACP titles that newer games store compressed (TitlesDataFormat 1,
// DEFLATE with wbits = -15). No allocation, no dependencies.
#pragma once
#include <cstddef>
#include <cstdint>

namespace rawinflate {

namespace detail {

struct State {
    uint8_t* out;
    size_t outlen, outcnt;
    const uint8_t* in;
    size_t inlen, incnt;
    uint32_t bitbuf;
    int bitcnt;
    bool error;
};

inline int bits(State* s, int need) {
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->incnt == s->inlen) { s->error = true; return 0; }
        val |= static_cast<uint32_t>(s->in[s->incnt++]) << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return static_cast<int>(val & ((1u << need) - 1));
}

struct Huffman {
    short* count;
    short* symbol;
};

inline int decode(State* s, const Huffman* h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= bits(s, 1);
        if (s->error) return -1;
        const int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

inline int construct(Huffman* h, const short* length, int n) {
    for (int len = 0; len <= 15; len++) h->count[len] = 0;
    for (int sym = 0; sym < n; sym++) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    short offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = offs[len] + h->count[len];
    for (int sym = 0; sym < n; sym++)
        if (length[sym] != 0) h->symbol[offs[length[sym]]++] = static_cast<short>(sym);
    return left;
}

inline bool codes(State* s, const Huffman* lencode, const Huffman* distcode) {
    static const short lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const short lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                   3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const short dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                    6145, 8193, 12289, 16385, 24577};
    static const short dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                   7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        int symbol = decode(s, lencode);
        if (symbol < 0 || s->error) return false;
        if (symbol < 256) {
            if (s->outcnt == s->outlen) return false;
            s->out[s->outcnt++] = static_cast<uint8_t>(symbol);
        } else if (symbol == 256) {
            return true;
        } else {
            symbol -= 257;
            if (symbol >= 29) return false;
            const int len = lbase[symbol] + bits(s, lext[symbol]);
            symbol = decode(s, distcode);
            if (symbol < 0 || symbol >= 30 || s->error) return false;
            const size_t dist = static_cast<size_t>(dbase[symbol] + bits(s, dext[symbol]));
            if (s->error || dist > s->outcnt || s->outcnt + len > s->outlen) return false;
            for (int i = 0; i < len; i++, s->outcnt++) s->out[s->outcnt] = s->out[s->outcnt - dist];
        }
    }
}

inline bool stored(State* s) {
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->incnt + 4 > s->inlen) return false;
    unsigned len = s->in[s->incnt] | (s->in[s->incnt + 1] << 8);
    const unsigned nlen = s->in[s->incnt + 2] | (s->in[s->incnt + 3] << 8);
    s->incnt += 4;
    if (len != (~nlen & 0xffff)) return false;
    if (s->incnt + len > s->inlen || s->outcnt + len > s->outlen) return false;
    while (len--) s->out[s->outcnt++] = s->in[s->incnt++];
    return true;
}

inline bool fixed(State* s) {
    static short lencnt[16], lensym[288], distcnt[16], distsym[30];
    static bool built = false;
    static Huffman lencode{lencnt, lensym}, distcode{distcnt, distsym};
    if (!built) {
        short lengths[288];
        int sym = 0;
        for (; sym < 144; sym++) lengths[sym] = 8;
        for (; sym < 256; sym++) lengths[sym] = 9;
        for (; sym < 280; sym++) lengths[sym] = 7;
        for (; sym < 288; sym++) lengths[sym] = 8;
        construct(&lencode, lengths, 288);
        for (sym = 0; sym < 30; sym++) lengths[sym] = 5;
        construct(&distcode, lengths, 30);
        built = true;
    }
    return codes(s, &lencode, &distcode);
}

inline bool dynamic(State* s) {
    static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    short lengths[320];
    short lencnt[16], lensym[288], distcnt[16], distsym[30];
    Huffman lencode{lencnt, lensym}, distcode{distcnt, distsym};
    const int nlen = bits(s, 5) + 257;
    const int ndist = bits(s, 5) + 1;
    const int ncode = bits(s, 4) + 4;
    if (s->error || nlen > 286 || ndist > 30) return false;
    int index = 0;
    for (; index < ncode; index++) lengths[order[index]] = static_cast<short>(bits(s, 3));
    for (; index < 19; index++) lengths[order[index]] = 0;
    if (s->error || construct(&lencode, lengths, 19) != 0) return false;
    index = 0;
    while (index < nlen + ndist) {
        int symbol = decode(s, &lencode);
        if (symbol < 0 || s->error) return false;
        if (symbol < 16) {
            lengths[index++] = static_cast<short>(symbol);
        } else {
            short len = 0;
            if (symbol == 16) {
                if (index == 0) return false;
                len = lengths[index - 1];
                symbol = 3 + bits(s, 2);
            } else if (symbol == 17) {
                symbol = 3 + bits(s, 3);
            } else {
                symbol = 11 + bits(s, 7);
            }
            if (s->error || index + symbol > nlen + ndist) return false;
            while (symbol--) lengths[index++] = len;
        }
    }
    if (lengths[256] == 0) return false;
    const int err = construct(&lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) return false;
    const int err2 = construct(&distcode, lengths + nlen, ndist);
    if (err2 < 0 || (err2 > 0 && ndist - distcode.count[0] != 1)) return false;
    return codes(s, &lencode, &distcode);
}

}  // namespace detail

/// Decodes raw DEFLATE data; returns the bytes written, or 0 on an error.
inline size_t raw(const void* in, size_t inlen, void* out, size_t outlen) {
    detail::State s{static_cast<uint8_t*>(out), outlen, 0, static_cast<const uint8_t*>(in), inlen, 0, 0, 0, false};
    int last;
    do {
        last = detail::bits(&s, 1);
        const int type = detail::bits(&s, 2);
        if (s.error) return 0;
        bool ok = false;
        if (type == 0) ok = detail::stored(&s);
        else if (type == 1) ok = detail::fixed(&s);
        else if (type == 2) ok = detail::dynamic(&s);
        if (!ok) return 0;
    } while (!last);
    return s.outcnt;
}

}  // namespace rawinflate
