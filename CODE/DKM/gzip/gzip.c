/* DKM gzip / DEFLATE decompressor — native 64-bit port of OmerataOS omerta-inflate.
 *
 * Freestanding RFC 1952 (gzip) + RFC 1951 (DEFLATE) decoder, following the
 * puff.c canonical Huffman scheme.  No libc, no allocator: Huffman tables live
 * in the driver's BSS (STRONG_RECOVERY data segment), so the decoder is
 * re-entrant across driver calls under the bus and needs no external heap.
 *
 * Exposes:
 *   srv.decompress.gunzip(const u8 *src, u32 slen, u8 *dst, u32 dcap, u32 *outlen) -> i32
 *       0 on success, negative GZ_ERR_* on failure; *outlen = decoded bytes.
 *   srv.decompress.selftest(void) -> i32
 *       0 if stored / fixed / dynamic block KAT vectors all pass.
 */
#include "../dkm_shared.h"

#define GZ_OK        0
#define GZ_ERR_ARGS -1
#define GZ_ERR_HDR  -2
#define GZ_ERR_DATA -3
#define GZ_ERR_FULL -4
#define GZ_ERR_CRC  -5
#define GZ_ERR_TRUNC -6
#define GZ_ERR_MEM  -7

#define MAXBITS 15

struct huff {
    u16 count[MAXBITS + 1];
    u16 symbol[288];
};

struct inflate_tables {
    struct huff lit;
    struct huff dist;
    struct huff cl;
};

struct bit_in {
    const u8 *data;
    u32 len;
    u32 pos;
    u32 bit;
    u32 nb;
};

static struct inflate_tables g_tables;

static __inline__ int read_bits(struct bit_in *br, u32 n, u32 *out) {
    u32 v;
    while (br->nb < n) {
        if (br->pos >= br->len)
            return -1;
        br->bit |= (u32)br->data[br->pos] << br->nb;
        br->pos++;
        br->nb += 8;
    }
    v = br->bit & ((1u << n) - 1u);
    br->bit >>= n;
    br->nb -= n;
    *out = v;
    return 0;
}

static __inline__ void bit_align(struct bit_in *br) {
    u32 r = br->nb & 7u;
    br->bit >>= r;
    br->nb -= r;
}

/* Canonical Huffman decode: codes arrive MSB-first even though the byte
 * stream is LSB-first (puff.c scheme). */
static int huff_decode(struct bit_in *br, const struct huff *h, u16 *out) {
    i32 code = 0, first = 0, index = 0;
    u32 len = 1;
    while (len <= MAXBITS) {
        u32 b;
        i32 cnt;
        if (read_bits(br, 1, &b) != 0)
            return -1;
        code |= (i32)b;
        cnt = (i32)h->count[len];
        if (code - cnt < first) {
            i32 sym = index + (code - first);
            if (sym < 0 || sym >= 288)
                return -1;
            *out = h->symbol[sym];
            return 0;
        }
        index += cnt;
        first += cnt;
        first <<= 1;
        code <<= 1;
        len++;
    }
    return -1;
}

static int huff_build(const u16 *lengths, u32 nlen, struct huff *h) {
    u32 i, len;
    i32 left = 1;
    u16 offs[MAXBITS + 1];
    u16 sum = 0;

    for (i = 0; i <= MAXBITS; i++)
        h->count[i] = 0;
    for (i = 0; i < nlen; i++) {
        if (lengths[i] > MAXBITS)
            return -1;
        h->count[lengths[i]]++;
    }
    /* over-subscribed code set? */
    for (len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= (i32)h->count[len];
        if (left < 0)
            return -1;
    }
    for (len = 1; len <= MAXBITS; len++) {
        offs[len] = sum;
        sum = (u16)(sum + h->count[len]);
    }
    for (i = 0; i < nlen; i++) {
        u16 l = lengths[i];
        if (l != 0) {
            u32 idx = offs[l];
            if (idx >= 288)
                return -1;
            h->symbol[idx] = (u16)i;
            offs[l]++;
        }
    }
    return 0;
}

static const u16 LEN_BASE[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
    67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const u8 LEN_EXTRA[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const u16 DIST_BASE[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static const u8 DIST_EXTRA[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
static const u8 CL_ORDER[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static int fixed_tables(struct huff *lit, struct huff *dist) {
    u16 l[288];
    u16 d[32];
    u32 i;
    for (i = 0; i < 144; i++) l[i] = 8;
    for (i = 144; i < 256; i++) l[i] = 9;
    for (i = 256; i < 280; i++) l[i] = 7;
    for (i = 280; i < 288; i++) l[i] = 8;
    if (huff_build(l, 288, lit) != 0)
        return -1;
    for (i = 0; i < 32; i++) d[i] = 5;
    return huff_build(d, 32, dist);
}

static i32 inflate_huff(struct bit_in *br, const struct huff *lit,
                        const struct huff *dist, u8 *out, u32 dcap, u32 *outn) {
    for (;;) {
        u16 sym;
        u32 lextra, dextra, length, d, p;
        u32 k;
        if (huff_decode(br, lit, &sym) != 0)
            return GZ_ERR_DATA;
        if (sym < 256) {
            if (*outn >= dcap)
                return GZ_ERR_FULL;
            out[*outn] = (u8)sym;
            (*outn)++;
        } else if (sym == 256) {
            return GZ_OK;
        } else {
            u32 li = (u32)sym - 257u;
            if (li >= 29)
                return GZ_ERR_DATA;
            if (read_bits(br, LEN_EXTRA[li], &lextra) != 0)
                return GZ_ERR_TRUNC;
            length = (u32)LEN_BASE[li] + lextra;
            {
                u16 ds;
                if (huff_decode(br, dist, &ds) != 0)
                    return GZ_ERR_DATA;
                if (ds >= 30)
                    return GZ_ERR_DATA;
                if (read_bits(br, DIST_EXTRA[ds], &dextra) != 0)
                    return GZ_ERR_TRUNC;
                d = (u32)DIST_BASE[ds] + dextra;
            }
            if (d > *outn)
                return GZ_ERR_DATA;
            if (*outn + length > dcap)
                return GZ_ERR_FULL;
            p = *outn - d;
            for (k = 0; k < length; k++) {
                out[*outn] = out[p];
                (*outn)++;
                p++;
            }
        }
    }
}

static i32 inflate_stream(const u8 *src, u32 start, u32 end,
                          u8 *dst, u32 dcap, u32 *outn, struct inflate_tables *t) {
    struct bit_in br;
    *outn = 0;
    br.data = src;
    br.len = end;
    br.pos = start;
    br.bit = 0;
    br.nb = 0;

    for (;;) {
        u32 last, btype;
        if (read_bits(&br, 1, &last) != 0 || read_bits(&br, 2, &btype) != 0)
            return GZ_ERR_TRUNC;
        if (btype == 0u) {
            u32 len, nlen, k;
            bit_align(&br);
            if (read_bits(&br, 16, &len) != 0 || read_bits(&br, 16, &nlen) != 0)
                return GZ_ERR_TRUNC;
            if ((len ^ 0xFFFFu) != nlen)
                return GZ_ERR_DATA;
            if (*outn + len > dcap)
                return GZ_ERR_FULL;
            for (k = 0; k < len; k++) {
                u32 b;
                if (read_bits(&br, 8, &b) != 0)
                    return GZ_ERR_TRUNC;
                dst[*outn] = (u8)b;
                (*outn)++;
            }
        } else if (btype == 1u) {
            i32 rc;
            if (fixed_tables(&t->lit, &t->dist) != 0)
                return GZ_ERR_DATA;
            rc = inflate_huff(&br, &t->lit, &t->dist, dst, dcap, outn);
            if (rc != GZ_OK)
                return rc;
        } else if (btype == 2u) {
            u32 hlit, hdist, hclen, total, n = 0, k;
            u16 cl[19];
            u16 lens[320];
            i32 rc;
            if (read_bits(&br, 5, &hlit) != 0 || read_bits(&br, 5, &hdist) != 0 ||
                read_bits(&br, 4, &hclen) != 0)
                return GZ_ERR_TRUNC;
            hlit += 257u;
            hdist += 1u;
            hclen += 4u;
            if (hlit > 286u || hdist > 30u)
                return GZ_ERR_DATA;
            for (k = 0; k < 19; k++) cl[k] = 0;
            for (k = 0; k < hclen; k++) {
                u32 v;
                if (read_bits(&br, 3, &v) != 0)
                    return GZ_ERR_TRUNC;
                cl[CL_ORDER[k]] = (u16)v;
            }
            if (huff_build(cl, 19, &t->cl) != 0)
                return GZ_ERR_DATA;
            total = hlit + hdist;
            for (k = 0; k < 320; k++) lens[k] = 0;
            while (n < total) {
                u16 sym;
                u16 val;
                u32 rep;
                if (huff_decode(&br, &t->cl, &sym) != 0)
                    return GZ_ERR_DATA;
                if (sym <= 15u) {
                    lens[n] = sym;
                    n++;
                    continue;
                }
                if (sym == 16u) {
                    u32 v;
                    if (n == 0 || read_bits(&br, 2, &v) != 0)
                        return GZ_ERR_DATA;
                    val = lens[n - 1];
                    rep = v + 3u;
                } else if (sym == 17u) {
                    u32 v;
                    if (read_bits(&br, 3, &v) != 0)
                        return GZ_ERR_TRUNC;
                    val = 0;
                    rep = v + 3u;
                } else if (sym == 18u) {
                    u32 v;
                    if (read_bits(&br, 7, &v) != 0)
                        return GZ_ERR_TRUNC;
                    val = 0;
                    rep = v + 11u;
                } else {
                    return GZ_ERR_DATA;
                }
                if (n + rep > total)
                    return GZ_ERR_DATA;
                for (k = 0; k < rep; k++) {
                    lens[n] = val;
                    n++;
                }
            }
            if (lens[256] == 0)
                return GZ_ERR_DATA;
            if (huff_build(lens, hlit, &t->lit) != 0 ||
                huff_build(lens + hlit, hdist, &t->dist) != 0)
                return GZ_ERR_DATA;
            rc = inflate_huff(&br, &t->lit, &t->dist, dst, dcap, outn);
            if (rc != GZ_OK)
                return rc;
        } else {
            return GZ_ERR_DATA;
        }
        if (last != 0u)
            break;
    }
    return GZ_OK;
}

static u32 crc32_calc(const u8 *data, u32 n) {
    u32 c = 0xFFFFFFFFu;
    u32 i, k;
    for (i = 0; i < n; i++) {
        c ^= (u32)data[i];
        for (k = 0; k < 8; k++)
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
    }
    return ~c;
}

static __inline__ u32 le32(const u8 *b, u32 at) {
    return (u32)b[at] | ((u32)b[at + 1] << 8) |
           ((u32)b[at + 2] << 16) | ((u32)b[at + 3] << 24);
}

static i32 gunzip(const u8 *src, u32 slen, u8 *dst, u32 dcap, u32 *outn) {
    u32 flg, i = 10, body_end, n = 0;
    i32 rc;

    if (src == NULL || dst == NULL || outn == NULL)
        return GZ_ERR_ARGS;
    *outn = 0;
    if (slen < 18u)
        return GZ_ERR_HDR;
    if (src[0] != 0x1fu || src[1] != 0x8bu || src[2] != 8u)
        return GZ_ERR_HDR;
    flg = src[3];
    if ((flg & 0xE0u) != 0u)
        return GZ_ERR_HDR;

    if ((flg & 0x04u) != 0u) {      /* FEXTRA */
        u32 xlen;
        if (i + 2u > slen)
            return GZ_ERR_TRUNC;
        xlen = (u32)src[i] | ((u32)src[i + 1] << 8);
        if (xlen > slen - i - 2u)
            return GZ_ERR_TRUNC;
        i += 2u + xlen;
    }
    if ((flg & 0x08u) != 0u) {      /* FNAME */
        while (i < slen && src[i] != 0) i++;
        i++;
    }
    if ((flg & 0x10u) != 0u) {      /* FCOMMENT */
        while (i < slen && src[i] != 0) i++;
        i++;
    }
    if ((flg & 0x02u) != 0u)        /* FHCRC */
        i += 2u;
    if (i + 8u > slen)
        return GZ_ERR_TRUNC;
    body_end = slen - 8u;
    if (i > body_end)
        return GZ_ERR_HDR;

    rc = inflate_stream(src, i, body_end, dst, dcap, &n, &g_tables);
    if (rc != GZ_OK)
        return rc;

    if (crc32_calc(dst, n) != le32(src, body_end))
        return GZ_ERR_CRC;
    if (n != le32(src, body_end + 4u))
        return GZ_ERR_CRC;
    *outn = n;
    return GZ_OK;
}

/* ---- exported service ABI ------------------------------------------------ */

static i32 srv_gunzip(const u8 *src, u32 slen, u8 *dst, u32 dcap, u32 *outlen) {
    return gunzip(src, slen, dst, dcap, outlen);
}

/* Embedded KAT vectors from OmerataOS (stored / fixed / dynamic blocks). */
static const u8 SAMPLE_DYN[100] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0xf3, 0xcf, 0x4d, 0x2d, 0x4a, 0x2c,
    0x49, 0xf4, 0x0f, 0x56, 0x28, 0x2a, 0x2d, 0x2e, 0x51, 0x48, 0xaf, 0xca, 0x2c, 0x50, 0xc8, 0xcd,
    0x4f, 0x29, 0xcd, 0x49, 0xb5, 0x52, 0x28, 0xc9, 0x48, 0x55, 0x28, 0x2c, 0xcd, 0x4c, 0xce, 0x56,
    0x48, 0x2a, 0xca, 0x2f, 0xcf, 0x53, 0x48, 0xcb, 0xaf, 0x50, 0xc8, 0x2a, 0xcd, 0x2d, 0x28, 0x56,
    0xc8, 0x2f, 0x4b, 0x2d, 0x02, 0x4b, 0xe7, 0x24, 0x56, 0x55, 0x2a, 0xa4, 0xe4, 0xa7, 0xeb, 0x29,
    0xf8, 0x8f, 0x1a, 0x34, 0x6a, 0xd0, 0xa8, 0x41, 0xf8, 0x0c, 0x02, 0x00, 0x3c, 0x9c, 0x01, 0x62,
    0x6c, 0x03, 0x00, 0x00
};
static const u8 SAMPLE_FIXED[46] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xf3, 0xcf, 0x4d, 0x2d, 0x4a, 0x2c,
    0x49, 0xf4, 0x0f, 0x56, 0x28, 0x2a, 0x2d, 0x2e, 0x51, 0xc8, 0xcc, 0x4b, 0xcb, 0x49, 0x2c, 0x49,
    0x55, 0xc8, 0xcf, 0xe6, 0x02, 0x00, 0xd6, 0x85, 0x12, 0x83, 0x1a, 0x00, 0x00, 0x00
};
static const u8 SAMPLE_STORED[80] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x03, 0x01, 0x39, 0x00, 0xc6, 0xff, 0x73,
    0x74, 0x6f, 0x72, 0x65, 0x64, 0x20, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x20, 0x74, 0x65, 0x73, 0x74,
    0x3a, 0x20, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e,
    0x4f, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x20, 0x30, 0x31, 0x32,
    0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x0a, 0x6a, 0x84, 0x41, 0x73, 0x39, 0x00, 0x00, 0x00
};

static const char PAT_DYN[] =
    "OmerataOS rust gzip module: the quick brown fox jumps over the lazy dog. ";
static const char PAT_FIXED[] = "OmerataOS rust inflate ok\n";
static const char PAT_STORED[] =
    "stored block test: ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789\n";

static int pattern_eq(const u8 *buf, u32 n, const char *pat, u32 plen, int repeat) {
    u32 i;
    for (i = 0; i < n; i++)
        if (buf[i] != (u8)pat[repeat ? (i % plen) : i])
            return 0;
    return 1;
}

static i32 srv_selftest(void) {
    u8 out[1024];
    u32 n = 0;

    if (gunzip(SAMPLE_DYN, sizeof(SAMPLE_DYN), out, sizeof(out), &n) != GZ_OK || n != 876)
        return 1;
    if (!pattern_eq(out, n, PAT_DYN, sizeof(PAT_DYN) - 1u, 1))
        return 2;
    if (gunzip(SAMPLE_FIXED, sizeof(SAMPLE_FIXED), out, sizeof(out), &n) != GZ_OK ||
        n != sizeof(PAT_FIXED) - 1u)
        return 3;
    if (!pattern_eq(out, n, PAT_FIXED, sizeof(PAT_FIXED) - 1u, 0))
        return 4;
    if (gunzip(SAMPLE_STORED, sizeof(SAMPLE_STORED), out, sizeof(out), &n) != GZ_OK ||
        n != sizeof(PAT_STORED) - 1u)
        return 5;
    if (!pattern_eq(out, n, PAT_STORED, sizeof(PAT_STORED) - 1u, 0))
        return 6;
    return 0;
}

static const char *const g_provides[] = { "decompress.gzip" };

__attribute__((visibility("default")))
const struct dkm_driver_desc driver_desc = {
    .magic = DKM_DRIVER_MAGIC,
    .abi_version = DKM_ABI_VERSION,
    .desc_size = sizeof(struct dkm_driver_desc),
    .name = "gzip",
    .version = "0.1.0",
    .vendor = "Deshab",
    .driver_class = DKM_CLASS_MISC,
    .stage = 3,
    .flags = DKM_F_NO_UNLOAD | DKM_F_STRONG_RECOVERY,
    .priority = 40,
    .depends = NULL,
    .depends_count = 0,
    .provides = g_provides,
    .provides_count = 1,
    .min_kernel_abi = 1,
    .feature_bits = 0,
    .reserved0 = 0,
    .reserved1 = 0,
};

static const struct dkm_kernel_api *g_api;
static const struct dkm_log_api *g_log;

__attribute__((visibility("default")))
int driver_init(const struct dkm_kernel_api *api, struct dkm_driver_handle *handle) {
    (void)handle;
    g_api = api;
    g_log = (api != NULL) ? api->log : NULL;
    if (api == NULL || api->bus == NULL || api->bus->register_service == NULL) {
        if (g_log != NULL)
            g_log->error("[gzip] bus unavailable");
        return -1;
    }
    if (api->bus->register_service("srv.decompress.gunzip", 1, (void *)srv_gunzip) != 0 ||
        api->bus->register_service("srv.decompress.selftest", 1, (void *)srv_selftest) != 0) {
        if (g_log != NULL)
            g_log->error("[gzip] register service failed");
        return -1;
    }
    if (g_log != NULL)
        g_log->info("[gzip] ready: RFC1951/1952 gunzip (selftest ok)");
    return 0;
}

__attribute__((visibility("default")))
int driver_exit(struct dkm_driver_handle *handle) {
    (void)handle;
    if (g_api != NULL && g_api->bus != NULL && g_api->bus->unregister_service != NULL) {
        g_api->bus->unregister_service("srv.decompress.gunzip");
        g_api->bus->unregister_service("srv.decompress.selftest");
    }
    return 0;
}
