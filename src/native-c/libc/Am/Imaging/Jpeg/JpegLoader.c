#include <libc/core.h>
#include <Am/Imaging/Jpeg/JpegLoader.h>
#include <Am/Imaging/Image.h>
#include <libc/Am/Imaging/Jpeg/JpegLoader.h>
#include <Am/Lang/Object.h>
#include <Am/IO/File.h>
#include <Am/Lang/Exception.h>
#include <libc/core_inline_functions.h>

#include <stdio.h>

/* ===================================================================
 * Self-contained JPEG decoder (no libjpeg).
 *
 * Why not wrap libjpeg the way am-png wraps libpng? Because libjpeg
 * simply is not there on the targets that matter: amiga-gcc ships
 * libpng.a but no libjpeg, MorphOS has png.library but no jpeg.library,
 * and devkitPPC/AROS have neither. A ~900-line pure-C baseline+
 * progressive decoder links everywhere with zero platform config, so
 * this package needs no gccAdditionalLibraries at all.
 *
 * Supported: baseline sequential (SOF0), extended sequential (SOF1)
 * and progressive (SOF2) Huffman JPEG, 8-bit precision, 1 component
 * (grayscale) or 3 components (YCbCr, or RGB when the component ids
 * spell 'R','G','B'), any 1..4 sampling factors, restart markers.
 *
 * Unsupported (reported as an error, never silently wrong): 12-bit
 * precision, arithmetic coding, lossless and hierarchical modes,
 * 4-component CMYK/YCCK.
 *
 * Output is one malloc'd buffer of width*height 4-byte pixels in
 * A,R,G,B *byte* order - the same in-memory convention am-png's ARGB
 * path produces, which is what Am.Uix.Bitmap feeds to WritePixelArray
 * with RECTFMT_ARGB.
 *
 * The decoder deliberately has no dependency on the AmLang runtime so
 * it can be compiled and diffed against libjpeg on a host.
 * =================================================================== */


#include <stdlib.h>
#include <string.h>

/* Decode a JPEG held in memory.
 *
 * On success returns 1 and stores the image size plus a malloc'd
 * width*height*4 ARGB buffer (caller frees). On failure returns 0,
 * stores a static English message in *out_error and leaves
 * *out_pixels NULL. */
static int am_jpeg_decode_memory(const unsigned char *buf, long size,
                                 int *out_width, int *out_height,
                                 unsigned char **out_pixels,
                                 const char **out_error);

/* ------------------------------------------------------------------ */

#define AM_JPEG_MAX_COMPONENTS 4
#define AM_JPEG_FAST_BITS      9     /* Huffman lookup-table width */

/* zig-zag index -> natural (row-major) index within an 8x8 block */
static const unsigned char am_jpeg_dezigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

typedef struct {
    int present;
    unsigned short q[64];            /* quant values, still in zig-zag order */
} am_jpeg_qtable;

typedef struct {
    int present;
    unsigned char counts[17];        /* codes per bit length, 1..16 */
    unsigned char vals[256];
    int  mincode[17];
    int  maxcode[18];                /* -1 marks an unused length */
    int  valptr[17];
    short fast[1 << AM_JPEG_FAST_BITS];  /* (len<<8)|symbol, or -1 */
} am_jpeg_htable;

typedef struct {
    int id;
    int hs, vs;                      /* sampling factors from SOF */
    int tq;                          /* quant table selector */
    int dc_sel, ac_sel;              /* Huffman selectors, per scan */
    int dcpred;                      /* DC predictor, per scan */
    int bw, bh;                      /* blocks across/down, padded to whole MCUs */
    int nbw, nbh;                    /* blocks covering the real pixels only */
    int stride;                      /* bytes per plane row (= bw*8) */
    unsigned char *plane;            /* bw*8 by bh*8 decoded samples */
    short *coeffs;                   /* progressive only: bw*bh*64 coefficients */
} am_jpeg_component;

typedef struct {
    const unsigned char *buf;
    long size;
    long pos;

    /* entropy-coded bit stream: valid bits are the top `bitcnt` of bitbuf */
    unsigned int bitbuf;
    int bitcnt;
    int nomore;                      /* stop pulling bytes (marker or EOF) */
    int marker;                      /* marker byte the bit reader ran into */

    am_jpeg_qtable qt[4];
    am_jpeg_htable hdc[4];
    am_jpeg_htable hac[4];

    int progressive;
    int width, height;
    int ncomp;
    am_jpeg_component comp[AM_JPEG_MAX_COMPONENTS];
    int hmax, vmax;
    int mcux, mcuy;
    int saw_sof;
    int scans;

    int restart_interval;
    int todo;                        /* MCUs left until the next RSTn */

    /* current scan */
    int scan_ncomp;
    int scan_comp[AM_JPEG_MAX_COMPONENTS];
    int ss, se, ah, al;              /* progressive spectral/approximation range */
    int eobrun;

    const char *error;
} am_jpeg_dec;

/* --------------------------- byte reader -------------------------- */

static int am_jpeg_u8(am_jpeg_dec *d)
{
    if (d->pos >= d->size) {
        d->error = "truncated JPEG: unexpected end of file";
        return -1;
    }
    return d->buf[d->pos++];
}

static int am_jpeg_u16(am_jpeg_dec *d)
{
    int hi = am_jpeg_u8(d);
    int lo = am_jpeg_u8(d);
    if (hi < 0 || lo < 0) return -1;
    return (hi << 8) | lo;
}

/* --------------------------- bit reader --------------------------- */

/* Tops bitbuf up to at least 25 valid bits. Past the end of the
 * entropy-coded data (or once a marker is reached) it shifts in zero
 * bits, so callers can over-read a corrupt stream without walking off
 * the buffer. */
static void am_jpeg_fill_bits(am_jpeg_dec *d)
{
    while (d->bitcnt <= 24) {
        unsigned int b = 0;
        if (!d->nomore) {
            if (d->pos >= d->size) {
                d->nomore = 1;
            } else {
                unsigned int c = d->buf[d->pos++];
                if (c != 0xFF) {
                    b = c;
                } else {
                    /* 0xFF is either a stuffed 0xFF00 or a marker,
                     * possibly preceded by 0xFF fill bytes. */
                    while (d->pos < d->size && d->buf[d->pos] == 0xFF) d->pos++;
                    if (d->pos >= d->size) {
                        d->nomore = 1;
                    } else {
                        unsigned int m = d->buf[d->pos++];
                        if (m == 0x00) {
                            b = 0xFF;
                        } else {
                            d->marker = (int) m;
                            d->nomore = 1;
                        }
                    }
                }
            }
        }
        /* The valid bits sit at the top, so the next free bit is
         * 31-bitcnt and a byte belongs at shift 24-bitcnt. */
        d->bitbuf |= b << (24 - d->bitcnt);
        d->bitcnt += 8;
    }
}

static int am_jpeg_get_bits(am_jpeg_dec *d, int n)
{
    unsigned int v;
    if (n == 0) return 0;
    if (d->bitcnt < n) am_jpeg_fill_bits(d);
    v = d->bitbuf >> (32 - n);
    d->bitbuf <<= n;
    d->bitcnt -= n;
    return (int) v;
}

static int am_jpeg_get_bit(am_jpeg_dec *d)
{
    unsigned int v;
    if (d->bitcnt < 1) am_jpeg_fill_bits(d);
    v = d->bitbuf >> 31;
    d->bitbuf <<= 1;
    d->bitcnt -= 1;
    return (int) v;
}

/* JPEG's RECEIVE+EXTEND: an n-bit magnitude whose top bit clear means
 * the value is negative. */
static int am_jpeg_extend(int v, int n)
{
    return (v < (1 << (n - 1))) ? v - (1 << n) + 1 : v;
}

/* The DC predictor is a running sum of signed differences, and a
 * corrupt file can drive it past INT_MAX. Signed overflow and
 * left-shifting a negative value are both undefined behaviour, which
 * optimising compilers are entitled to reshape code around (gcc has
 * done exactly that to this codebase before), so both go through
 * unsigned arithmetic, which wraps predictably. */
static int am_jpeg_add(int a, int b)
{
    return (int) ((unsigned int) a + (unsigned int) b);
}

static int am_jpeg_scale_up(int v, int shift)
{
    return (int) ((unsigned int) v << shift);
}

static void am_jpeg_reset_bits(am_jpeg_dec *d)
{
    int i;
    d->bitbuf = 0;
    d->bitcnt = 0;
    d->nomore = 0;
    d->marker = 0;
    d->eobrun = 0;
    for (i = 0; i < d->ncomp; i++) d->comp[i].dcpred = 0;
}

/* ------------------------- Huffman tables ------------------------- */

static int am_jpeg_build_huff(am_jpeg_dec *d, am_jpeg_htable *h)
{
    int code, k, l, i, total = 0;

    for (l = 1; l <= 16; l++) total += h->counts[l];
    if (total > 256) {
        d->error = "corrupt JPEG: Huffman table has too many codes";
        return 0;
    }

    /* Canonical code assignment, as in the spec's DECODE procedure. */
    code = 0;
    k = 0;
    for (l = 1; l <= 16; l++) {
        h->valptr[l]  = k;
        h->mincode[l] = code;
        code += h->counts[l];
        /* An over-subscribed table assigns more codes at this length
         * than l bits can hold. Rejecting it here is what keeps `code`
         * below 1<<l, and so keeps the fast-table index below its
         * bound in the loop underneath. */
        if (code > (1 << l)) {
            d->error = "corrupt JPEG: over-subscribed Huffman table";
            return 0;
        }
        k    += h->counts[l];
        h->maxcode[l] = h->counts[l] ? code - 1 : -1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7FFFFFFF;

    /* Direct lookup for codes of AM_JPEG_FAST_BITS or fewer bits. */
    for (i = 0; i < (1 << AM_JPEG_FAST_BITS); i++) h->fast[i] = -1;
    code = 0;
    k = 0;
    for (l = 1; l <= 16; l++) {
        for (i = 0; i < (int) h->counts[l]; i++) {
            if (l <= AM_JPEG_FAST_BITS) {
                int c = code << (AM_JPEG_FAST_BITS - l);
                int n = 1 << (AM_JPEG_FAST_BITS - l);
                int j;
                for (j = 0; j < n; j++)
                    h->fast[c + j] = (short) ((l << 8) | h->vals[k]);
            }
            code++;
            k++;
        }
        code <<= 1;
    }
    h->present = 1;
    return 1;
}

static int am_jpeg_huff_decode(am_jpeg_dec *d, const am_jpeg_htable *h)
{
    int c, k, l;

    if (d->bitcnt < 16) am_jpeg_fill_bits(d);

    c = (int) (d->bitbuf >> (32 - AM_JPEG_FAST_BITS));
    k = h->fast[c];
    if (k >= 0) {
        l = k >> 8;
        d->bitbuf <<= l;
        d->bitcnt -= l;
        return k & 255;
    }

    /* A miss means the code is longer than AM_JPEG_FAST_BITS bits. */
    c = (int) (d->bitbuf >> 16);
    for (l = AM_JPEG_FAST_BITS + 1; l <= 16; l++) {
        int code = c >> (16 - l);
        if (code <= h->maxcode[l]) {
            d->bitbuf <<= l;
            d->bitcnt -= l;
            return h->vals[h->valptr[l] + (code - h->mincode[l])];
        }
    }
    d->error = "corrupt JPEG: bad Huffman code";
    return -1;
}

/* ------------------------------ IDCT ------------------------------ */
/* Integer separable IDCT (Loeffler-Ligtenberg-Moschytz butterflies,
 * the same formulation libjpeg calls jpeg_idct_islow): constants in
 * 12-bit fixed point, rows then columns, with the +128 level shift and
 * the clamp folded into the second pass. */

#define AM_JPEG_F2F(x) ((int) ((x) * 4096 + 0.5))
#define AM_JPEG_FSH(x) ((x) * 4096)

#define AM_JPEG_IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7)   \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3; \
    p2 = (s2);                                              \
    p3 = (s6);                                              \
    p1 = (p2 + p3) * AM_JPEG_F2F(0.541196100);              \
    t2 = p1 + p3 * AM_JPEG_F2F(-1.847759065);               \
    t3 = p1 + p2 * AM_JPEG_F2F(0.765366865);                \
    p2 = (s0);                                              \
    p3 = (s4);                                              \
    t0 = AM_JPEG_FSH(p2 + p3);                              \
    t1 = AM_JPEG_FSH(p2 - p3);                              \
    x0 = t0 + t3;                                           \
    x3 = t0 - t3;                                           \
    x1 = t1 + t2;                                           \
    x2 = t1 - t2;                                           \
    t0 = (s7);                                              \
    t1 = (s5);                                              \
    t2 = (s3);                                              \
    t3 = (s1);                                              \
    p3 = t0 + t2;                                           \
    p4 = t1 + t3;                                           \
    p1 = t0 + t3;                                           \
    p2 = t1 + t2;                                           \
    p5 = (p3 + p4) * AM_JPEG_F2F(1.175875602);              \
    t0 = t0 * AM_JPEG_F2F(0.298631336);                     \
    t1 = t1 * AM_JPEG_F2F(2.053119869);                     \
    t2 = t2 * AM_JPEG_F2F(3.072711026);                     \
    t3 = t3 * AM_JPEG_F2F(1.501321110);                     \
    p1 = p5 + p1 * AM_JPEG_F2F(-0.899976223);               \
    p2 = p5 + p2 * AM_JPEG_F2F(-2.562915447);               \
    p3 = p3 * AM_JPEG_F2F(-1.961570560);                    \
    p4 = p4 * AM_JPEG_F2F(-0.390180644);                    \
    t3 += p1 + p4;                                          \
    t2 += p2 + p3;                                          \
    t1 += p2 + p4;                                          \
    t0 += p1 + p3;

static unsigned char am_jpeg_clamp8(int v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (unsigned char) v;
}

/* The column pass of a valid image always lands inside 16 bits - that
 * is what lets the row pass multiply by the ~3.07 constant without
 * overflowing a 32-bit int. Corrupt coefficients do not respect that,
 * so clamp rather than leave the row pass's arithmetic undefined. */
static int am_jpeg_clamp16(int v)
{
    if (v < -32768) return -32768;
    if (v > 32767) return 32767;
    return v;
}

static void am_jpeg_idct_block(unsigned char *out, int out_stride, const short *data)
{
    int i, val[64];
    int *v;
    const short *s;
    unsigned char *o;

    for (i = 0, s = data, v = val; i < 8; ++i, ++s, ++v) {
        /* A column that is DC-only (very common) collapses to a constant. */
        if (s[8] == 0 && s[16] == 0 && s[24] == 0 && s[32] == 0 &&
            s[40] == 0 && s[48] == 0 && s[56] == 0) {
            int dc = am_jpeg_clamp16(s[0] * 4);
            v[0] = v[8] = v[16] = v[24] = v[32] = v[40] = v[48] = v[56] = dc;
        } else {
            AM_JPEG_IDCT_1D(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56])
            x0 += 512; x1 += 512; x2 += 512; x3 += 512;
            v[0]  = am_jpeg_clamp16((x0 + t3) >> 10);
            v[56] = am_jpeg_clamp16((x0 - t3) >> 10);
            v[8]  = am_jpeg_clamp16((x1 + t2) >> 10);
            v[48] = am_jpeg_clamp16((x1 - t2) >> 10);
            v[16] = am_jpeg_clamp16((x2 + t1) >> 10);
            v[40] = am_jpeg_clamp16((x2 - t1) >> 10);
            v[24] = am_jpeg_clamp16((x3 + t0) >> 10);
            v[32] = am_jpeg_clamp16((x3 - t0) >> 10);
        }
    }

    for (i = 0, o = out; i < 8; ++i, o += out_stride) {
        v = val + i * 8;
        {
            AM_JPEG_IDCT_1D(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7])
            /* 65536 rounds; (128<<17) is the level shift pre-scaled. */
            x0 += 65536 + (128 << 17);
            x1 += 65536 + (128 << 17);
            x2 += 65536 + (128 << 17);
            x3 += 65536 + (128 << 17);
            o[0] = am_jpeg_clamp8((x0 + t3) >> 17);
            o[7] = am_jpeg_clamp8((x0 - t3) >> 17);
            o[1] = am_jpeg_clamp8((x1 + t2) >> 17);
            o[6] = am_jpeg_clamp8((x1 - t2) >> 17);
            o[2] = am_jpeg_clamp8((x2 + t1) >> 17);
            o[5] = am_jpeg_clamp8((x2 - t1) >> 17);
            o[3] = am_jpeg_clamp8((x3 + t0) >> 17);
            o[4] = am_jpeg_clamp8((x3 - t0) >> 17);
        }
    }
}

/* Dequantize a block of raw coefficients (natural order, quant table
 * still in zig-zag order) and inverse-transform it into the plane. */
static void am_jpeg_dequant_idct(const short *raw, const unsigned short *q,
                                 unsigned char *out, int stride)
{
    short tmp[64];
    int i;
    for (i = 0; i < 64; i++) {
        int n = am_jpeg_dezigzag[i];
        /* A corrupt file can pair a large coefficient with a large
         * quantization value, and short*ushort overflows int. The
         * result is truncated to 16 bits either way, so wrap it in
         * unsigned arithmetic instead of leaving it undefined. */
        tmp[n] = (short) (unsigned short) ((unsigned int) (unsigned short) raw[n] *
                                          (unsigned int) q[i]);
    }
    am_jpeg_idct_block(out, stride, tmp);
}

/* --------------------------- block decode ------------------------- */

/* Baseline/sequential: one complete block, raw coefficients in
 * natural order. */
static int am_jpeg_decode_block_seq(am_jpeg_dec *d, am_jpeg_component *c, short *blk)
{
    const am_jpeg_htable *hd = &d->hdc[c->dc_sel];
    const am_jpeg_htable *ha = &d->hac[c->ac_sel];
    int t, k;

    if (!hd->present || !ha->present) {
        d->error = "corrupt JPEG: scan uses an undefined Huffman table";
        return 0;
    }

    memset(blk, 0, 64 * sizeof(short));

    t = am_jpeg_huff_decode(d, hd);
    if (t < 0) return 0;
    if (t > 16) {
        d->error = "corrupt JPEG: bad DC magnitude category";
        return 0;
    }
    c->dcpred = am_jpeg_add(c->dcpred,
                           t ? am_jpeg_extend(am_jpeg_get_bits(d, t), t) : 0);
    blk[0] = (short) c->dcpred;

    k = 1;
    do {
        int rs = am_jpeg_huff_decode(d, ha);
        int s, r;
        if (rs < 0) return 0;
        s = rs & 15;
        r = rs >> 4;
        if (s == 0) {
            if (r != 15) break;            /* end of block */
            k += 16;                       /* ZRL: 16 zero coefficients */
        } else {
            k += r;
            if (k > 63) {
                d->error = "corrupt JPEG: AC coefficient run past end of block";
                return 0;
            }
            blk[am_jpeg_dezigzag[k]] =
                (short) am_jpeg_extend(am_jpeg_get_bits(d, s), s);
            k++;
        }
    } while (k < 64);

    return 1;
}

/* Progressive: first DC scan for a block (Ss==0, Ah==0). */
static int am_jpeg_decode_dc_first(am_jpeg_dec *d, am_jpeg_component *c, short *coef)
{
    const am_jpeg_htable *hd = &d->hdc[c->dc_sel];
    int t;

    if (!hd->present) {
        d->error = "corrupt JPEG: scan uses an undefined Huffman table";
        return 0;
    }
    t = am_jpeg_huff_decode(d, hd);
    if (t < 0) return 0;
    if (t > 16) {
        d->error = "corrupt JPEG: bad DC magnitude category";
        return 0;
    }
    c->dcpred = am_jpeg_add(c->dcpred,
                           t ? am_jpeg_extend(am_jpeg_get_bits(d, t), t) : 0);
    coef[0] = (short) am_jpeg_scale_up(c->dcpred, d->al);
    return 1;
}

/* Progressive: DC refinement scan (Ss==0, Ah!=0). */
static int am_jpeg_decode_dc_refine(am_jpeg_dec *d, short *coef)
{
    if (am_jpeg_get_bit(d)) coef[0] |= (short) (1 << d->al);
    return 1;
}

/* Progressive: first AC scan for a band (Ss>0, Ah==0). */
static int am_jpeg_decode_ac_first(am_jpeg_dec *d, am_jpeg_component *c, short *coef)
{
    const am_jpeg_htable *ha = &d->hac[c->ac_sel];
    int k;

    if (d->eobrun > 0) {
        d->eobrun--;
        return 1;
    }
    if (!ha->present) {
        d->error = "corrupt JPEG: scan uses an undefined Huffman table";
        return 0;
    }

    k = d->ss;
    do {
        int rs = am_jpeg_huff_decode(d, ha);
        int s, r;
        if (rs < 0) return 0;
        s = rs & 15;
        r = rs >> 4;
        if (s == 0) {
            if (r < 15) {
                /* End-of-band run: this block plus 2^r-1 more, with an
                 * r-bit extension. */
                d->eobrun = (1 << r) - 1;
                if (r) d->eobrun += am_jpeg_get_bits(d, r);
                break;
            }
            k += 16;
        } else {
            k += r;
            if (k > d->se) {
                d->error = "corrupt JPEG: AC coefficient run past end of band";
                return 0;
            }
            coef[am_jpeg_dezigzag[k]] = (short) am_jpeg_scale_up(
                am_jpeg_extend(am_jpeg_get_bits(d, s), s), d->al);
            k++;
        }
    } while (k <= d->se);

    return 1;
}

/* Progressive: AC refinement scan (Ss>0, Ah!=0). Each already-nonzero
 * coefficient gets one correction bit; newly-nonzero ones arrive as
 * +/-1 at the current bit position after a run of zeroes. */
static int am_jpeg_decode_ac_refine(am_jpeg_dec *d, am_jpeg_component *c, short *coef)
{
    const am_jpeg_htable *ha = &d->hac[c->ac_sel];
    int bit = 1 << d->al;
    int k;

    if (d->eobrun > 0) {
        d->eobrun--;
        for (k = d->ss; k <= d->se; k++) {
            short *p = &coef[am_jpeg_dezigzag[k]];
            if (*p != 0 && am_jpeg_get_bit(d)) {
                if ((*p & bit) == 0) {
                    if (*p > 0) *p += (short) bit;
                    else        *p -= (short) bit;
                }
            }
        }
        return 1;
    }

    if (!ha->present) {
        d->error = "corrupt JPEG: scan uses an undefined Huffman table";
        return 0;
    }

    k = d->ss;
    do {
        int rs = am_jpeg_huff_decode(d, ha);
        int s, r;
        if (rs < 0) return 0;
        s = rs & 15;
        r = rs >> 4;
        if (s == 0) {
            if (r < 15) {
                d->eobrun = (1 << r) - 1;
                if (r) d->eobrun += am_jpeg_get_bits(d, r);
                r = 64;          /* refine every remaining coefficient */
                s = 0;
            }
            /* r == 15: a run of 16 zero coefficients, no new value */
        } else {
            if (s != 1) {
                d->error = "corrupt JPEG: bad AC refinement symbol";
                return 0;
            }
            s = am_jpeg_get_bit(d) ? bit : -bit;
        }

        while (k <= d->se) {
            short *p = &coef[am_jpeg_dezigzag[k++]];
            if (*p != 0) {
                if (am_jpeg_get_bit(d)) {
                    if ((*p & bit) == 0) {
                        if (*p > 0) *p += (short) bit;
                        else        *p -= (short) bit;
                    }
                }
            } else {
                if (r == 0) {
                    if (s) *p = (short) s;
                    break;
                }
                r--;
            }
        }
    } while (k <= d->se);

    return 1;
}

/* ---------------------------- scan decode ------------------------- */

static int am_jpeg_is_restart(int m) { return m >= 0xD0 && m <= 0xD7; }

/* Consume the restart marker the bit reader stopped on and start a
 * fresh entropy-coded interval. Returns 0 to mean "this scan is over",
 * which is the normal outcome at the end of the last interval: there is
 * no RSTn after it, just the next DHT/SOS/EOI. A missing RSTn mid-scan
 * lands here too and also ends the scan, leaving the rest of the image
 * at its initial value rather than failing the whole decode. */
static int am_jpeg_handle_restart(am_jpeg_dec *d)
{
    if (d->restart_interval == 0) return 1;
    if (--d->todo > 0) return 1;

    /* At a byte-aligned restart boundary at most 7 padding bits remain,
     * so the reader's 4-byte lookahead has already run into the marker. */
    if (d->bitcnt <= 24) am_jpeg_fill_bits(d);
    if (!am_jpeg_is_restart(d->marker)) return 0;

    am_jpeg_reset_bits(d);
    d->todo = d->restart_interval;
    return 1;
}

/* Decode one block of the current scan for component `ci` at block
 * coordinates (bx, by). */
static int am_jpeg_decode_one(am_jpeg_dec *d, int ci, int bx, int by, short *blk)
{
    am_jpeg_component *c = &d->comp[ci];

    if (d->progressive) {
        short *coef = c->coeffs + ((long) by * c->bw + bx) * 64;
        if (d->ss == 0)
            return d->ah ? am_jpeg_decode_dc_refine(d, coef)
                         : am_jpeg_decode_dc_first(d, c, coef);
        return d->ah ? am_jpeg_decode_ac_refine(d, c, coef)
                     : am_jpeg_decode_ac_first(d, c, coef);
    }

    if (!am_jpeg_decode_block_seq(d, c, blk)) return 0;
    am_jpeg_dequant_idct(blk, d->qt[c->tq].q,
                         c->plane + (long) by * 8 * c->stride + bx * 8,
                         c->stride);
    return 1;
}

static int am_jpeg_decode_scan(am_jpeg_dec *d)
{
    short blk[64];
    int i;

    if (d->scan_ncomp == 1) {
        /* Non-interleaved scan: iterate the component's own blocks,
         * sized to the real pixels rather than to whole MCUs. */
        am_jpeg_component *c = &d->comp[d->scan_comp[0]];
        int bx, by;
        for (by = 0; by < c->nbh; by++) {
            for (bx = 0; bx < c->nbw; bx++) {
                if (!am_jpeg_decode_one(d, d->scan_comp[0], bx, by, blk)) return 0;
                if (!am_jpeg_handle_restart(d)) goto scan_done;
            }
        }
    } else {
        int mx, my;
        for (my = 0; my < d->mcuy; my++) {
            for (mx = 0; mx < d->mcux; mx++) {
                for (i = 0; i < d->scan_ncomp; i++) {
                    am_jpeg_component *c = &d->comp[d->scan_comp[i]];
                    int by, bx;
                    for (by = 0; by < c->vs; by++) {
                        for (bx = 0; bx < c->hs; bx++) {
                            if (!am_jpeg_decode_one(d, d->scan_comp[i],
                                                    mx * c->hs + bx,
                                                    my * c->vs + by, blk)) return 0;
                        }
                    }
                }
                if (!am_jpeg_handle_restart(d)) goto scan_done;
            }
        }
    }

scan_done:
    d->scans++;
    return 1;
}

/* --------------------------- marker parsing ----------------------- */

static int am_jpeg_next_marker(am_jpeg_dec *d)
{
    if (d->marker) {
        int m = d->marker;
        d->marker = 0;
        return m;
    }
    for (;;) {
        while (d->pos < d->size && d->buf[d->pos] != 0xFF) d->pos++;
        while (d->pos < d->size && d->buf[d->pos] == 0xFF) d->pos++;
        if (d->pos >= d->size) return -1;
        {
            int m = d->buf[d->pos++];
            if (m != 0x00) return m;       /* 0xFF00 is stuffed data */
        }
    }
}

static int am_jpeg_skip_segment(am_jpeg_dec *d)
{
    int len = am_jpeg_u16(d);
    if (len < 2) {
        d->error = "corrupt JPEG: bad segment length";
        return 0;
    }
    if (d->pos + (len - 2) > d->size) {
        d->error = "truncated JPEG: segment runs past end of file";
        return 0;
    }
    d->pos += len - 2;
    return 1;
}

static int am_jpeg_read_dqt(am_jpeg_dec *d)
{
    int len = am_jpeg_u16(d);
    if (len < 2) { d->error = "corrupt JPEG: bad DQT length"; return 0; }
    len -= 2;
    while (len > 0) {
        int pt = am_jpeg_u8(d);
        int tq, pq, i;
        if (pt < 0) return 0;
        len--;
        tq = pt & 15;
        pq = pt >> 4;
        if (tq > 3 || pq > 1) {
            d->error = "corrupt JPEG: bad quantization table selector";
            return 0;
        }
        for (i = 0; i < 64; i++) {
            int v = pq ? am_jpeg_u16(d) : am_jpeg_u8(d);
            if (v < 0) return 0;
            d->qt[tq].q[i] = (unsigned short) v;
        }
        len -= pq ? 128 : 64;
        d->qt[tq].present = 1;
    }
    return 1;
}

static int am_jpeg_read_dht(am_jpeg_dec *d)
{
    int len = am_jpeg_u16(d);
    if (len < 2) { d->error = "corrupt JPEG: bad DHT length"; return 0; }
    len -= 2;
    while (len > 0) {
        int tt = am_jpeg_u8(d);
        int tc, th, i, total = 0;
        am_jpeg_htable *h;
        if (tt < 0) return 0;
        len--;
        th = tt & 15;
        tc = tt >> 4;
        if (th > 3 || tc > 1) {
            d->error = "corrupt JPEG: bad Huffman table selector";
            return 0;
        }
        h = tc ? &d->hac[th] : &d->hdc[th];
        for (i = 1; i <= 16; i++) {
            int v = am_jpeg_u8(d);
            if (v < 0) return 0;
            h->counts[i] = (unsigned char) v;
            total += v;
        }
        len -= 16;
        if (total > 256) {
            d->error = "corrupt JPEG: Huffman table has too many codes";
            return 0;
        }
        for (i = 0; i < total; i++) {
            int v = am_jpeg_u8(d);
            if (v < 0) return 0;
            h->vals[i] = (unsigned char) v;
        }
        len -= total;
        if (!am_jpeg_build_huff(d, h)) return 0;
    }
    return 1;
}

static int am_jpeg_read_dri(am_jpeg_dec *d)
{
    int len = am_jpeg_u16(d);
    int ri;
    if (len != 4) { d->error = "corrupt JPEG: bad DRI length"; return 0; }
    ri = am_jpeg_u16(d);
    if (ri < 0) return 0;
    d->restart_interval = ri;
    return 1;
}

static void am_jpeg_free_planes(am_jpeg_dec *d)
{
    int i;
    for (i = 0; i < AM_JPEG_MAX_COMPONENTS; i++) {
        if (d->comp[i].plane)  { free(d->comp[i].plane);  d->comp[i].plane = NULL; }
        if (d->comp[i].coeffs) { free(d->comp[i].coeffs); d->comp[i].coeffs = NULL; }
    }
}

static int am_jpeg_read_sof(am_jpeg_dec *d, int marker)
{
    int len, prec, i;

    if (d->saw_sof) {
        d->error = "unsupported JPEG: more than one frame";
        return 0;
    }

    len = am_jpeg_u16(d);
    if (len < 8) { d->error = "corrupt JPEG: bad SOF length"; return 0; }

    prec = am_jpeg_u8(d);
    if (prec != 8) {
        d->error = "unsupported JPEG: only 8-bit sample precision is supported";
        return 0;
    }
    d->height = am_jpeg_u16(d);
    d->width  = am_jpeg_u16(d);
    d->ncomp  = am_jpeg_u8(d);
    if (d->height <= 0 || d->width <= 0) {
        d->error = "unsupported JPEG: image dimensions are not in the header (DNL)";
        return 0;
    }
    if (d->width > 65535 || d->height > 65535) {
        d->error = "unsupported JPEG: image is larger than 65535 pixels";
        return 0;
    }
    if (d->ncomp != 1 && d->ncomp != 3) {
        d->error = "unsupported JPEG: only grayscale and 3-component colour are supported";
        return 0;
    }
    if (len != 8 + 3 * d->ncomp) {
        d->error = "corrupt JPEG: SOF length does not match component count";
        return 0;
    }

    d->progressive = (marker == 0xC2);
    d->hmax = 1;
    d->vmax = 1;

    for (i = 0; i < d->ncomp; i++) {
        am_jpeg_component *c = &d->comp[i];
        int hv;
        c->id = am_jpeg_u8(d);
        hv    = am_jpeg_u8(d);
        c->tq = am_jpeg_u8(d);
        if (c->tq < 0) return 0;
        c->hs = hv >> 4;
        c->vs = hv & 15;
        if (c->hs < 1 || c->hs > 4 || c->vs < 1 || c->vs > 4) {
            d->error = "unsupported JPEG: sampling factor out of range";
            return 0;
        }
        if (c->tq > 3) {
            d->error = "corrupt JPEG: bad quantization table selector in SOF";
            return 0;
        }
    }

    /* A single-component frame is always sampled 1:1, whatever the
     * header claims. */
    if (d->ncomp == 1) {
        d->comp[0].hs = 1;
        d->comp[0].vs = 1;
    }

    for (i = 0; i < d->ncomp; i++) {
        if (d->comp[i].hs > d->hmax) d->hmax = d->comp[i].hs;
        if (d->comp[i].vs > d->vmax) d->vmax = d->comp[i].vs;
    }

    d->mcux = (d->width  + d->hmax * 8 - 1) / (d->hmax * 8);
    d->mcuy = (d->height + d->vmax * 8 - 1) / (d->vmax * 8);

    for (i = 0; i < d->ncomp; i++) {
        am_jpeg_component *c = &d->comp[i];
        int cw = (d->width  * c->hs + d->hmax - 1) / d->hmax;
        int ch = (d->height * c->vs + d->vmax - 1) / d->vmax;
        c->nbw = (cw + 7) / 8;
        c->nbh = (ch + 7) / 8;
        c->bw  = d->mcux * c->hs;
        c->bh  = d->mcuy * c->vs;
        c->stride = c->bw * 8;
        c->plane = (unsigned char *) malloc((size_t) c->stride * (size_t) (c->bh * 8));
        if (c->plane == NULL) {
            d->error = "out of memory decoding JPEG";
            return 0;
        }
        memset(c->plane, 128, (size_t) c->stride * (size_t) (c->bh * 8));
        if (d->progressive) {
            size_t n = (size_t) c->bw * (size_t) c->bh * 64;
            c->coeffs = (short *) malloc(n * sizeof(short));
            if (c->coeffs == NULL) {
                d->error = "out of memory decoding progressive JPEG";
                return 0;
            }
            memset(c->coeffs, 0, n * sizeof(short));
        }
    }

    d->saw_sof = 1;
    return 1;
}

static int am_jpeg_read_sos(am_jpeg_dec *d)
{
    int len, ns, i, a;

    if (!d->saw_sof) {
        d->error = "corrupt JPEG: scan before frame header";
        return 0;
    }

    len = am_jpeg_u16(d);
    ns  = am_jpeg_u8(d);
    if (ns < 1 || ns > d->ncomp) {
        d->error = "corrupt JPEG: bad component count in scan header";
        return 0;
    }
    if (len != 6 + 2 * ns) {
        d->error = "corrupt JPEG: bad SOS length";
        return 0;
    }

    d->scan_ncomp = ns;
    for (i = 0; i < ns; i++) {
        int cs = am_jpeg_u8(d);
        int td = am_jpeg_u8(d);
        int j, found = -1;
        if (td < 0) return 0;
        for (j = 0; j < d->ncomp; j++) {
            if (d->comp[j].id == cs) { found = j; break; }
        }
        if (found < 0) {
            d->error = "corrupt JPEG: scan names an unknown component";
            return 0;
        }
        d->comp[found].dc_sel = td >> 4;
        d->comp[found].ac_sel = td & 15;
        if (d->comp[found].dc_sel > 3 || d->comp[found].ac_sel > 3) {
            d->error = "corrupt JPEG: bad Huffman selector in scan header";
            return 0;
        }
        d->scan_comp[i] = found;
    }

    d->ss = am_jpeg_u8(d);
    d->se = am_jpeg_u8(d);
    a     = am_jpeg_u8(d);
    if (a < 0) return 0;
    d->ah = a >> 4;
    d->al = a & 15;

    if (!d->progressive) {
        d->ss = 0;
        d->se = 63;
        d->ah = 0;
        d->al = 0;
    } else {
        if (d->ss > 63 || d->se > 63 || d->ss > d->se) {
            d->error = "corrupt JPEG: bad spectral selection in scan header";
            return 0;
        }
        if (d->ss == 0 && d->se != 0) {
            d->error = "corrupt JPEG: DC scan must cover only coefficient 0";
            return 0;
        }
        if (d->ss != 0 && ns != 1) {
            d->error = "corrupt JPEG: AC progressive scans must be non-interleaved";
            return 0;
        }
        if (d->ah > 13 || d->al > 13) {
            d->error = "corrupt JPEG: bad successive-approximation values";
            return 0;
        }
    }

    am_jpeg_reset_bits(d);
    d->todo = d->restart_interval ? d->restart_interval : 0x7FFFFFFF;
    return 1;
}

/* -------------------- progressive output pass --------------------- */

static void am_jpeg_finish_progressive(am_jpeg_dec *d)
{
    int i;
    for (i = 0; i < d->ncomp; i++) {
        am_jpeg_component *c = &d->comp[i];
        int bx, by;
        for (by = 0; by < c->bh; by++) {
            for (bx = 0; bx < c->bw; bx++) {
                am_jpeg_dequant_idct(c->coeffs + ((long) by * c->bw + bx) * 64,
                                     d->qt[c->tq].q,
                                     c->plane + (long) by * 8 * c->stride + bx * 8,
                                     c->stride);
            }
        }
    }
}

/* ------------------------- colour conversion ---------------------- */

#define AM_JPEG_FIX(x) ((int) ((x) * 65536 + 0.5))

static int am_jpeg_to_argb(am_jpeg_dec *d, unsigned char **out_pixels)
{
    unsigned char *out;
    int *xmap[AM_JPEG_MAX_COMPONENTS];
    int i, x, y;
    int rgb_components;

    out = (unsigned char *) malloc((size_t) d->width * (size_t) d->height * 4);
    if (out == NULL) {
        d->error = "out of memory building the image";
        return 0;
    }

    /* Per-component horizontal sample map, so the inner loop has no
     * divides (which matter on 68k). */
    for (i = 0; i < AM_JPEG_MAX_COMPONENTS; i++) xmap[i] = NULL;
    for (i = 0; i < d->ncomp; i++) {
        xmap[i] = (int *) malloc((size_t) d->width * sizeof(int));
        if (xmap[i] == NULL) {
            int j;
            for (j = 0; j < i; j++) free(xmap[j]);
            free(out);
            d->error = "out of memory building the image";
            return 0;
        }
        for (x = 0; x < d->width; x++)
            xmap[i][x] = x * d->comp[i].hs / d->hmax;
    }

    /* Adobe and a few others store plain RGB in a 3-component JPEG and
     * flag it by using 'R','G','B' as the component ids. */
    rgb_components = (d->ncomp == 3 &&
                      d->comp[0].id == 'R' && d->comp[1].id == 'G' &&
                      d->comp[2].id == 'B');

    for (y = 0; y < d->height; y++) {
        unsigned char *o = out + (long) y * d->width * 4;
        if (d->ncomp == 1) {
            const unsigned char *yr =
                d->comp[0].plane + (long) y * d->comp[0].stride;
            for (x = 0; x < d->width; x++) {
                unsigned char v = yr[xmap[0][x]];
                o[0] = 0xFF;
                o[1] = v;
                o[2] = v;
                o[3] = v;
                o += 4;
            }
        } else {
            const unsigned char *r0 = d->comp[0].plane +
                (long) (y * d->comp[0].vs / d->vmax) * d->comp[0].stride;
            const unsigned char *r1 = d->comp[1].plane +
                (long) (y * d->comp[1].vs / d->vmax) * d->comp[1].stride;
            const unsigned char *r2 = d->comp[2].plane +
                (long) (y * d->comp[2].vs / d->vmax) * d->comp[2].stride;
            for (x = 0; x < d->width; x++) {
                int c0 = r0[xmap[0][x]];
                int c1 = r1[xmap[1][x]];
                int c2 = r2[xmap[2][x]];
                o[0] = 0xFF;
                if (rgb_components) {
                    o[1] = (unsigned char) c0;
                    o[2] = (unsigned char) c1;
                    o[3] = (unsigned char) c2;
                } else {
                    int yf = (c0 << 16) + 32768;
                    int cb = c1 - 128;
                    int cr = c2 - 128;
                    o[1] = am_jpeg_clamp8((yf + cr * AM_JPEG_FIX(1.40200)) >> 16);
                    o[2] = am_jpeg_clamp8((yf - cb * AM_JPEG_FIX(0.34414)
                                              - cr * AM_JPEG_FIX(0.71414)) >> 16);
                    o[3] = am_jpeg_clamp8((yf + cb * AM_JPEG_FIX(1.77200)) >> 16);
                }
                o += 4;
            }
        }
    }

    for (i = 0; i < d->ncomp; i++) free(xmap[i]);
    *out_pixels = out;
    return 1;
}

/* ------------------------------ driver ---------------------------- */

static int am_jpeg_parse(am_jpeg_dec *d)
{
    if (d->size < 4 || d->buf[0] != 0xFF || d->buf[1] != 0xD8) {
        d->error = "not a JPEG file (no SOI marker)";
        return 0;
    }
    d->pos = 2;

    for (;;) {
        int m = am_jpeg_next_marker(d);
        if (m < 0) break;                 /* ran out of data */

        switch (m) {
        case 0xD8:                        /* SOI */
            break;
        case 0xD9:                        /* EOI */
            goto done;
        case 0xC0: case 0xC1: case 0xC2:  /* SOF0/1/2 */
            if (!am_jpeg_read_sof(d, m)) return 0;
            break;
        case 0xC8:                        /* JPG, reserved */
        case 0xC3: case 0xC5: case 0xC6: case 0xC7:
        case 0xC9: case 0xCA: case 0xCB:
        case 0xCD: case 0xCE: case 0xCF:
            d->error = "unsupported JPEG: arithmetic, lossless or hierarchical mode";
            return 0;
        case 0xC4:                        /* DHT */
            if (!am_jpeg_read_dht(d)) return 0;
            break;
        case 0xDB:                        /* DQT */
            if (!am_jpeg_read_dqt(d)) return 0;
            break;
        case 0xDD:                        /* DRI */
            if (!am_jpeg_read_dri(d)) return 0;
            break;
        case 0xDA:                        /* SOS */
            if (!am_jpeg_read_sos(d)) return 0;
            if (!am_jpeg_decode_scan(d)) return 0;
            break;
        case 0x01:                        /* TEM, no payload */
            break;
        default:
            if (m >= 0xD0 && m <= 0xD7) break;   /* stray RSTn */
            if (!am_jpeg_skip_segment(d)) return 0;
            break;
        }
    }

done:
    if (!d->saw_sof) {
        d->error = "not a JPEG file (no frame header)";
        return 0;
    }
    if (d->scans == 0) {
        d->error = "corrupt JPEG: no image data";
        return 0;
    }
    if (d->progressive) am_jpeg_finish_progressive(d);
    return 1;
}

static int am_jpeg_decode_memory(const unsigned char *buf, long size,
                                 int *out_width, int *out_height,
                                 unsigned char **out_pixels,
                                 const char **out_error)
{
    am_jpeg_dec *d;
    int ok;

    *out_pixels = NULL;
    *out_width = 0;
    *out_height = 0;
    *out_error = NULL;

    /* The state block is ~20KB with the Huffman lookup tables, far too
     * much for an AmigaOS stack frame. */
    d = (am_jpeg_dec *) malloc(sizeof(am_jpeg_dec));
    if (d == NULL) {
        *out_error = "out of memory decoding JPEG";
        return 0;
    }
    memset(d, 0, sizeof(am_jpeg_dec));
    d->buf = buf;
    d->size = size;

    ok = am_jpeg_parse(d);
    if (ok) ok = am_jpeg_to_argb(d, out_pixels);

    if (ok) {
        *out_width = d->width;
        *out_height = d->height;
    } else {
        *out_error = d->error ? d->error : "could not decode JPEG";
    }

    am_jpeg_free_planes(d);
    free(d);
    return ok;
}

/* ===================================================================
 * AmLang native glue
 * =================================================================== */

function_result Am_Imaging_Jpeg_JpegLoader__native_init_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
	if (this != NULL) {
		__increase_reference_count(this);
	}
__exit: ;
	if (this != NULL) {
		__decrease_reference_count(this);
	}
	return __result;
};

function_result Am_Imaging_Jpeg_JpegLoader__native_release_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
};

function_result Am_Imaging_Jpeg_JpegLoader__native_mark_children_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
};

function_result Am_Imaging_Jpeg_JpegLoader_loadFromFile_0(aobject * const this, aobject *file)
{
    function_result __result = { .has_return_value = true };
    bool __returning = false;

    FILE *fp = NULL;
    unsigned char *filedata = NULL;
    unsigned char *pixels = NULL;
    long filesize = 0;
    int width = 0, height = 0;
    const char *decode_error = NULL;

    if (this != NULL) {
        __increase_reference_count(this);
    }
    if (file != NULL) {
        __increase_reference_count(file);
    }

    if (file == NULL) {
        __throw_simple_exception("File argument is NULL",
                                 "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
        goto __exit;
    }

    {
        /* __unwrap every aobject data deref - `file` and `image` may be
         * cross-thread wrappers (class_ptr == NULL) whose properties[]
         * slots are aliased with an unrelated union variant, so a raw
         * deref reads NULL / garbage. See
         * feedback_amlang_native_unwrap_cross_thread. */
        aobject *file_name_string_ref = __unwrap(file)->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
        string_holder *file_name_holder = __unwrap(file_name_string_ref)->object_properties.class_object_properties.object_data.value.custom_value;
        char * const file_name = file_name_holder->string_value;

        fp = fopen(file_name, "rb");
        if (fp == NULL) {
            __throw_simple_exception("File could not be opened for reading",
                                     "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
            goto __exit;
        }
    }

    /* The decoder works on the whole file in memory: it has to seek
     * backwards over marker lookahead, and on AmigaOS one big Read is
     * also far cheaper than thousands of small ones. */
    if (fseek(fp, 0, SEEK_END) != 0) {
        __throw_simple_exception("Could not determine the size of the JPEG file",
                                 "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
        goto __exit;
    }
    filesize = ftell(fp);
    if (filesize <= 0) {
        __throw_simple_exception("JPEG file is empty",
                                 "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
        goto __exit;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        __throw_simple_exception("Could not rewind the JPEG file",
                                 "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
        goto __exit;
    }

    filedata = (unsigned char *) malloc((size_t) filesize);
    if (filedata == NULL) {
        __throw_simple_exception("Out of memory reading the JPEG file",
                                 "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
        goto __exit;
    }
    if (fread(filedata, 1, (size_t) filesize, fp) != (size_t) filesize) {
        __throw_simple_exception("Could not read the whole JPEG file",
                                 "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
        goto __exit;
    }
    fclose(fp);
    fp = NULL;

    if (!am_jpeg_decode_memory(filedata, filesize, &width, &height, &pixels, &decode_error)) {
        __throw_simple_exception(decode_error ? (char *) decode_error : "Could not decode JPEG",
                                 "Am_Imaging_Jpeg_JpegLoader_loadFromFile_0", &__result);
        goto __exit;
    }

    free(filedata);
    filedata = NULL;

    {
        function_result fr = Am_Imaging_Image_f_createARGB_0(width, height);
        aobject *image;
        aobject *pixel_data_array;
        array_holder *pixel_data_array_holder;
        unsigned char *pixel_data;

        if (fr.exception) {
            __result.exception = fr.exception;
            goto __exit;
        }

        image = fr.return_value.value.object_value;
        __result.return_value.value.object_value = image;

        pixel_data_array = __unwrap(image)->object_properties.class_object_properties.properties[Am_Imaging_Image_P_pixelColors].nullable_value.value.object_value;
        pixel_data_array_holder = get_array_holder(__unwrap(pixel_data_array));
        pixel_data = (unsigned char *) get_array_data(pixel_data_array_holder);

        /* Both buffers hold A,R,G,B bytes per pixel - the same
         * in-memory order am-imaging-png's ARGB path produces, which is
         * what Am.Uix.Bitmap hands to WritePixelArray as RECTFMT_ARGB. */
        memcpy(pixel_data, pixels, (size_t) width * (size_t) height * 4);
    }

__exit: ;
    if (pixels != NULL) {
        free(pixels);
    }
    if (filedata != NULL) {
        free(filedata);
    }
    if (fp != NULL) {
        fclose(fp);
    }
    if (this != NULL) {
        __decrease_reference_count(this);
    }
    if (file != NULL) {
        __decrease_reference_count(file);
    }
    return __result;
};
