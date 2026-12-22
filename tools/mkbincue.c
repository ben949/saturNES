/*
 * mkbincue.c - turn an ISO 9660 image (2048-byte sectors, read from stdin)
 * into a raw MODE1/2352 .bin and its .cue: the format of real Saturn disc
 * dumps, which SAROO and other drive emulators accept.
 *
 * Each 2352-byte sector: 12-byte sync, BCD MSF header (mode 1), the 2048
 * data bytes, EDC (CRC32 over sync + header + data), 8 zero bytes, and the
 * P/Q Reed-Solomon parity (ECMA-130 RSPC).
 *
 * Usage: xorrisofs ... -o - cd | mkbincue out/basename
 * Writes out/basename.bin and out/basename.cue. Built with the host compiler
 * by the Makefile (replaces tools/make_bin_cue.py, same output).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t ecc_f[256], ecc_b[256];
static uint32_t edc_tab[256];

static void tables(void)
{
    int i, k;
    for (i = 0; i < 256; i++) {
        uint32_t e = (uint32_t)i;
        const uint8_t j = (uint8_t)((i << 1) ^ ((i & 0x80) ? 0x11D : 0));
        ecc_f[i] = j;
        ecc_b[i ^ j] = (uint8_t)i;
        for (k = 0; k < 8; k++)
            e = (e >> 1) ^ ((e & 1) ? 0xD8018001u : 0);
        edc_tab[i] = e;
    }
}

static uint32_t edc(const uint8_t *p, size_t n)
{
    uint32_t e = 0;
    while (n--)
        e = (e >> 8) ^ edc_tab[(e ^ *p++) & 0xFF];
    return e;
}

/* src: the sector from its header on (byte 12); out: 2 x major_count bytes */
static void ecc_block(const uint8_t *src, int major_count, int minor_count,
                      int major_mult, int minor_inc, uint8_t *out)
{
    const int size = major_count * minor_count;
    int major, minor;
    for (major = 0; major < major_count; major++) {
        int index = (major >> 1) * major_mult + (major & 1);
        uint8_t a = 0, b = 0;
        for (minor = 0; minor < minor_count; minor++) {
            const uint8_t t = src[index];
            index += minor_inc;
            if (index >= size)
                index -= size;
            a ^= t;
            b ^= t;
            a = ecc_f[a];
        }
        a = ecc_b[ecc_f[a] ^ b];
        out[major] = a;
        out[major + major_count] = (uint8_t)(a ^ b);
    }
}

static uint8_t bcd(unsigned n)
{
    return (uint8_t)(((n / 10) << 4) | (n % 10));
}

int main(int argc, char **argv)
{
    static uint8_t s[2352];
    char *path;
    const char *base, *slash;
    FILE *bin, *cue;
    unsigned lba = 0;
    size_t got;
    uint32_t e;

    if (argc != 2) {
        fprintf(stderr, "usage: xorrisofs ... -o - dir | %s out/basename\n", argv[0]);
        return 2;
    }
    tables();
    path = malloc(strlen(argv[1]) + 9);
    if (!path)
        return 1;
    /* written as .bin.tmp and renamed at the end: a failed run leaves no
     * .bin that make would take as up to date */
    sprintf(path, "%s.bin.tmp", argv[1]);
    bin = fopen(path, "wb");
    if (!bin) {
        perror(path);
        return 1;
    }
    for (;;) {
        memset(s + 16, 0, 2048);
        got = fread(s + 16, 1, 2048, stdin);
        if (got == 0)
            break;
        memset(s + 1, 0xFF, 10);
        s[0] = 0;
        s[11] = 0;
        {
            const unsigned a = lba + 150;
            s[12] = bcd(a / (60 * 75));
            s[13] = bcd((a / 75) % 60);
            s[14] = bcd(a % 75);
            s[15] = 1;
        }
        e = edc(s, 0x810);
        s[0x810] = (uint8_t)e;
        s[0x811] = (uint8_t)(e >> 8);
        s[0x812] = (uint8_t)(e >> 16);
        s[0x813] = (uint8_t)(e >> 24);
        memset(s + 0x814, 0, 8);
        ecc_block(s + 12, 86, 24, 2, 86, s + 0x81C);
        ecc_block(s + 12, 52, 43, 86, 88, s + 0x8C8);
        if (fwrite(s, 1, sizeof s, bin) != sizeof s) {
            perror(path);
            return 1;
        }
        lba++;
        if (got < 2048)
            break;
    }
    if (fclose(bin) != 0 || lba == 0) {
        fprintf(stderr, "%s: no image read\n", argv[1]);
        remove(path);
        return 1;
    }
    {
        char *done = malloc(strlen(argv[1]) + 5);
        if (!done)
            return 1;
        sprintf(done, "%s.bin", argv[1]);
        if (rename(path, done) != 0) {
            perror(done);
            remove(path);
            return 1;
        }
        free(done);
    }
    sprintf(path, "%s.cue", argv[1]);
    cue = fopen(path, "wb");
    if (!cue) {
        perror(path);
        return 1;
    }
    slash = strrchr(argv[1], '/');
    base = slash ? slash + 1 : argv[1];
    fprintf(cue, "FILE \"%s.bin\" BINARY\r\n  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n", base);
    if (fclose(cue) != 0) {
        perror(path);
        return 1;
    }
    printf("%s.bin: %u sectors\n", argv[1], lba);
    free(path);
    return 0;
}
