// plain sha1 so we don't need openssl on either mac or linux (used for the program cache, spec 13)
#include "net_utils.h"
#include <stdio.h>
#include <string.h>

// everything sha1 needs to remember while we feed it a file
struct sha1_state {
    uint32_t h[5];        // the running hash
    uint64_t total;       // bytes fed in so far
    uint8_t block[64];    // bytes waiting to fill a 64 byte block
};

// rotate bits left, bits that fall off the left come back on the right
static uint32_t rotl(uint32_t x, int n)
{
    return (x << n) | (x >> (32 - n));
}

// mix one 64 byte block into the hash, this is the core of sha1
static void sha1_block(uint32_t h[5], const uint8_t *data)
{
    uint32_t w[80];

    // first 16 words come straight from the data, big endian
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)data[i * 4] << 24) | ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) | (uint32_t)data[i * 4 + 3];
    }
    // the rest are built from earlier words
    for (int i = 16; i < 80; i++) {
        w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    // work on copies, add them back at the end
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

    // 80 rounds, every 20 rounds use a different mixing function and constant
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5A827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }
        // shuffle the five words along by one
        uint32_t temp = rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rotl(b, 30);
        b = a;
        a = temp;
    }

    // add this block's result into the running hash
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

// sha1 always starts from these fixed numbers
static void sha1_start(struct sha1_state *s)
{
    s->h[0] = 0x67452301;
    s->h[1] = 0xEFCDAB89;
    s->h[2] = 0x98BADCFE;
    s->h[3] = 0x10325476;
    s->h[4] = 0xC3D2E1F0;
    s->total = 0;
}

// feed bytes in one at a time, simple and fast enough
static void sha1_add(struct sha1_state *s, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        // put the byte in the next free spot of the block
        s->block[s->total % 64] = data[i];
        s->total++;
        // block is full, mix it in
        if (s->total % 64 == 0) {
            sha1_block(s->h, s->block);
        }
    }
}

// add padding and length, then print the hash as 40 hex chars
static void sha1_finish(struct sha1_state *s, char *hex_out)
{
    // remember the length before padding changes total
    uint64_t bits = s->total * 8;

    // padding starts with a single 1 bit
    uint8_t one = 0x80;
    sha1_add(s, &one, 1);

    // then zeros until there are exactly 8 bytes left in the block
    uint8_t zero = 0x00;
    while (s->total % 64 != 56) {
        sha1_add(s, &zero, 1);
    }

    // last 8 bytes are the original length in bits, big endian
    uint8_t len_bytes[8];
    for (int i = 0; i < 8; i++) {
        len_bytes[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha1_add(s, len_bytes, 8);

    // each of the 5 words becomes 8 hex chars
    for (int i = 0; i < 5; i++) {
        snprintf(hex_out + i * 8, 9, "%08x", s->h[i]);
    }
    hex_out[40] = '\0';
}

// hash a whole file, returns -1 if we can't open it
int sha1_file(const char *path, char *hash_out, int *size_out)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }

    struct sha1_state s;
    sha1_start(&s);

    // read the file 8 KB at a time and feed it in
    uint8_t buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        sha1_add(&s, buf, n);
    }
    fclose(fp);

    // caller may also want the file size, which we counted anyway
    if (size_out != NULL) {
        *size_out = (int)s.total;
    }
    sha1_finish(&s, hash_out);
    return 0;
}
