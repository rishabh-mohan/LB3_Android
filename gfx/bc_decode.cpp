/*
 * Clean-room BC1-BC3 (DXT1-5) texture emulation & hardware ASTC/ETC2 transcoding
 * for mobile GPUs lacking Vulkan textureCompressionBC.
 *
 * Adapted from our original standalone d3d9_bcemu.cpp for lb3-clean:
 *   - DXT1       -> ASTC 4x4 LDR (D3DFMT_AST4, single-plane D=0) when supported
 *   - DXT2/3/4/5 -> ETC2_R8G8B8A8 (D3DFMT_ETC8, 1 byte/px) when supported
 *   - Fallback   -> fast zero-divide software RGBA8 (D3DFMT_A8R8G8B8)
 */
#include "d3d9_internal.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>

namespace {

constexpr D3DFORMAT D3DFMT_AST4 = static_cast<D3DFORMAT>(MAKEFOURCC('A', 'S', 'T', '4'));
constexpr D3DFORMAT D3DFMT_ETC8 = static_cast<D3DFORMAT>(MAKEFOURCC('E', 'T', 'C', '8'));

enum BcHostMode : uint8_t {
    BC_RGBA8      = 0,
    BC_ASTC4      = 1,
    BC_ETC2_RGBA8 = 2,
};

bool g_decided  = false;
bool g_emulate  = false;
bool g_use_astc = false;
bool g_use_etc2 = false;
std::mutex g_bc_lock;

struct BcTex   { D3DFORMAT fmt; BcHostMode mode; };
struct BcSurf  { void *tex; uint32_t sub; };
struct BcLevel { uint32_t guest; uint32_t pitch; uint32_t rows; };
struct BcLock  { uint8_t *host; INT host_pitch; RECT r; };

std::unordered_map<void *, BcTex>              g_tex;
std::unordered_map<void *, BcSurf>             g_surf;
std::map<std::pair<void *, uint32_t>, BcLevel> g_levels;
std::map<std::pair<void *, uint32_t>, BcLock>  g_locks;

static inline bool is_dxt(uint32_t f) {
    return f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3
        || f == D3DFMT_DXT4 || f == D3DFMT_DXT5;
}

static inline uint32_t block_bytes(D3DFORMAT f) {
    return (f == D3DFMT_DXT1) ? 8u : 16u;
}

static inline int clamp8(int v) {
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static inline void rgb565(uint16_t v, uint8_t *o) {
    uint32_t r = (v >> 11) & 31u;
    uint32_t g = (v >> 5) & 63u;
    uint32_t b = v & 31u;
    o[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
    o[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
    o[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
}

/* Fast zero-divide BC1/2/3 -> BGRA8 block decoder */
static inline void decode_block(D3DFORMAT f, const uint8_t *b, uint8_t *out, int pitch, int w, int h) {
    uint8_t alpha[16];
    const uint8_t *cb = b;
    bool has_alpha_blk = false;
    if (f == D3DFMT_DXT2 || f == D3DFMT_DXT3) {
        has_alpha_blk = true;
        for (int i = 0; i < 8; i++) {
            uint8_t byte = b[i];
            alpha[2 * i + 0] = static_cast<uint8_t>((byte & 15u) * 17u);
            alpha[2 * i + 1] = static_cast<uint8_t>((byte >> 4) * 17u);
        }
        cb = b + 8;
    } else if (f == D3DFMT_DXT4 || f == D3DFMT_DXT5) {
        has_alpha_blk = true;
        uint8_t a[8];
        uint32_t a0 = b[0], a1 = b[1];
        a[0] = static_cast<uint8_t>(a0);
        a[1] = static_cast<uint8_t>(a1);
        if (a0 > a1) {
            /* Exact integer /7 via reciprocal multiply (0x92493 >> 22) */
            for (int i = 1; i < 7; i++) {
                uint32_t num = (7u - static_cast<uint32_t>(i)) * a0 + static_cast<uint32_t>(i) * a1;
                a[i + 1] = static_cast<uint8_t>((num * 0x92493u) >> 22);
            }
        } else {
            /* Exact integer /5 via reciprocal multiply (0xCCCD >> 18) */
            for (int i = 1; i < 5; i++) {
                uint32_t num = (5u - static_cast<uint32_t>(i)) * a0 + static_cast<uint32_t>(i) * a1;
                a[i + 1] = static_cast<uint8_t>((num * 0xCCCDu) >> 18);
            }
            a[6] = 0;
            a[7] = 255;
        }
        uint64_t bits = static_cast<uint64_t>(b[2])
                      | (static_cast<uint64_t>(b[3]) << 8)
                      | (static_cast<uint64_t>(b[4]) << 16)
                      | (static_cast<uint64_t>(b[5]) << 24)
                      | (static_cast<uint64_t>(b[6]) << 32)
                      | (static_cast<uint64_t>(b[7]) << 40);
        for (int i = 0; i < 16; i++)
            alpha[i] = a[(bits >> (3 * i)) & 7u];
        cb = b + 8;
    }

    uint16_t c0 = static_cast<uint16_t>(cb[0] | (cb[1] << 8));
    uint16_t c1 = static_cast<uint16_t>(cb[2] | (cb[3] << 8));
    uint8_t col[4][4];
    rgb565(c0, col[0]);
    rgb565(c1, col[1]);
    col[0][3] = col[1][3] = col[2][3] = col[3][3] = 255;

    if (c0 > c1 || f != D3DFMT_DXT1) {
        for (int k = 0; k < 3; k++) {
            col[2][k] = static_cast<uint8_t>(((2u * col[0][k] + col[1][k]) * 0xAAABu) >> 17);
            col[3][k] = static_cast<uint8_t>(((col[0][k] + 2u * col[1][k]) * 0xAAABu) >> 17);
        }
    } else {
        for (int k = 0; k < 3; k++) {
            col[2][k] = static_cast<uint8_t>((col[0][k] + col[1][k]) >> 1);
            col[3][k] = 0;
        }
        col[3][3] = 0;
    }

    uint32_t pal[4];
    for (int k = 0; k < 4; k++) {
        pal[k] = static_cast<uint32_t>(col[k][2])
               | (static_cast<uint32_t>(col[k][1]) << 8)
               | (static_cast<uint32_t>(col[k][0]) << 16)
               | (static_cast<uint32_t>(col[k][3]) << 24);
    }

    uint32_t idx = static_cast<uint32_t>(cb[4])
                 | (static_cast<uint32_t>(cb[5]) << 8)
                 | (static_cast<uint32_t>(cb[6]) << 16)
                 | (static_cast<uint32_t>(cb[7]) << 24);
    int yh = h < 4 ? h : 4;
    int xw = w < 4 ? w : 4;

    if (!has_alpha_blk) {
        for (int y = 0; y < yh; y++) {
            uint32_t *row = reinterpret_cast<uint32_t *>(out + y * pitch);
            uint32_t ridx = idx >> (8 * y);
            for (int x = 0; x < xw; x++)
                row[x] = pal[(ridx >> (2 * x)) & 3u];
        }
    } else {
        for (int y = 0; y < yh; y++) {
            uint32_t *row = reinterpret_cast<uint32_t *>(out + y * pitch);
            uint32_t ridx = idx >> (8 * y);
            const uint8_t *arow = alpha + 4 * y;
            for (int x = 0; x < xw; x++)
                row[x] = (pal[(ridx >> (2 * x)) & 3u] & 0x00FFFFFFu) | (static_cast<uint32_t>(arow[x]) << 24);
        }
    }
}

void decode_rect(D3DFORMAT f, const BcLevel &lv, const RECT &r, uint8_t *host, INT host_pitch) {
    uint32_t bb = block_bytes(f);
    uint8_t *arena = vm_arena();
    for (LONG by = r.top; by < r.bottom; by += 4) {
        for (LONG bx = r.left; bx < r.right; bx += 4) {
            const uint8_t *blk = arena + lv.guest + static_cast<uint32_t>(by / 4) * lv.pitch
                               + static_cast<uint32_t>(bx / 4) * bb;
            uint8_t *o = host + (by - r.top) * host_pitch + (bx - r.left) * 4;
            decode_block(f, blk, o, host_pitch, static_cast<int>(r.right - bx), static_cast<int>(r.bottom - by));
        }
    }
}

/* ---- Hardware ASTC 4x4 LDR Transcoder for DXT1 (single-plane D=0) ---- */

static const uint8_t kIntOfTrits[243] = {
    0,  1,  2,  4,  5,  6,  8,  9, 10, 16, 17, 18, 20, 21, 22, 24, 25, 26,
    3,  7, 15, 19, 23, 27, 12, 13, 14, 32, 33, 34, 36, 37, 38, 40, 41, 42,
   48, 49, 50, 52, 53, 54, 56, 57, 58, 35, 39, 47, 51, 55, 59, 44, 45, 46,
   64, 65, 66, 68, 69, 70, 72, 73, 74, 80, 81, 82, 84, 85, 86, 88, 89, 90,
   67, 71, 79, 83, 87, 91, 76, 77, 78,128,129,130,132,133,134,136,137,138,
  144,145,146,148,149,150,152,153,154,131,135,143,147,151,155,140,141,142,
  160,161,162,164,165,166,168,169,170,176,177,178,180,181,182,184,185,186,
  163,167,175,179,183,187,172,173,174,192,193,194,196,197,198,200,201,202,
  208,209,210,212,213,214,216,217,218,195,199,207,211,215,219,204,205,206,
   96, 97, 98,100,101,102,104,105,106,112,113,114,116,117,118,120,121,122,
   99,103,111,115,119,123,108,109,110,224,225,226,228,229,230,232,233,234,
  240,241,242,244,245,246,248,249,250,227,231,239,243,247,251,236,237,238,
   28, 29, 30, 60, 61, 62, 92, 93, 94,156,157,158,188,189,190,220,221,222,
   31, 63,127,159,191,255,252,253,254,
};

static inline uint8_t astc_bitrev8(uint8_t x) {
#if defined(__clang__) && defined(__has_builtin)
#if __has_builtin(__builtin_bitreverse8)
    return __builtin_bitreverse8(x);
#endif
#endif
    x = static_cast<uint8_t>(((x & 0xF0u) >> 4) | ((x & 0x0Fu) << 4));
    x = static_cast<uint8_t>(((x & 0xCCu) >> 2) | ((x & 0x33u) << 2));
    return static_cast<uint8_t>(((x & 0xAAu) >> 1) | ((x & 0x55u) << 1));
}

static inline void astc_write_bits(uint8_t *buf, uint32_t offset, uint32_t count, uint32_t val) {
    uint32_t bo = offset >> 3;
    uint32_t bi = offset & 7u;
    uint32_t m = ((1u << count) - 1u) << bi;
    uint32_t v = (val & ((1u << count) - 1u)) << bi;
    buf[bo] = static_cast<uint8_t>((buf[bo] & ~m) | (v & 0xFFu));
    if (bi + count > 8u)
        buf[bo + 1] = static_cast<uint8_t>((buf[bo + 1] & ~(m >> 8)) | ((v >> 8) & 0xFFu));
    if (bi + count > 16u)
        buf[bo + 2] = static_cast<uint8_t>((buf[bo + 2] & ~(m >> 16)) | ((v >> 16) & 0xFFu));
}

static inline void astc_encode_trits(const uint8_t *vals, uint32_t count, uint32_t bits, uint8_t *buf, uint32_t offset) {
    uint32_t mask = (1u << bits) - 1u;
    uint32_t i = 0;
    for (; i + 5 <= count; i += 5) {
        uint32_t t0 = vals[i + 0] >> bits, t1 = vals[i + 1] >> bits, t2 = vals[i + 2] >> bits;
        uint32_t t3 = vals[i + 3] >> bits, t4 = vals[i + 4] >> bits;
        uint8_t T = kIntOfTrits[(((t4 * 3u + t3) * 3u + t2) * 3u + t1) * 3u + t0];
        astc_write_bits(buf, offset, bits + 2u, (vals[i + 0] & mask) | (((T >> 0) & 3u) << bits)); offset += bits + 2u;
        astc_write_bits(buf, offset, bits + 2u, (vals[i + 1] & mask) | (((T >> 2) & 3u) << bits)); offset += bits + 2u;
        astc_write_bits(buf, offset, bits + 1u, (vals[i + 2] & mask) | (((T >> 4) & 1u) << bits)); offset += bits + 1u;
        astc_write_bits(buf, offset, bits + 2u, (vals[i + 3] & mask) | (((T >> 5) & 3u) << bits)); offset += bits + 2u;
        astc_write_bits(buf, offset, bits + 1u, (vals[i + 4] & mask) | (((T >> 7) & 1u) << bits)); offset += bits + 1u;
    }
    if (i < count) {
        uint32_t rem = count - i;
        uint32_t t0 = vals[i] >> bits;
        uint32_t t1 = rem > 1 ? (vals[i + 1] >> bits) : 0u;
        uint32_t t2 = rem > 2 ? (vals[i + 2] >> bits) : 0u;
        uint32_t t3 = rem > 3 ? (vals[i + 3] >> bits) : 0u;
        uint8_t T = kIntOfTrits[((t3 * 3u + t2) * 3u + t1) * 3u + t0];
        static const uint8_t tbits[4]  = { 2, 2, 1, 2 };
        static const uint8_t tshift[4] = { 0, 2, 4, 5 };
        for (uint32_t j = 0; j < rem; j++) {
            uint32_t tb = tbits[j];
            uint32_t pack = (vals[i + j] & mask) | (((T >> tshift[j]) & ((1u << tb) - 1u)) << bits);
            astc_write_bits(buf, offset, bits + tb, pack);
            offset += bits + tb;
        }
    }
}

static inline void astc_void_extent(uint8_t *pcb, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    pcb[0] = 0xFC; pcb[1] = 0xFD;
    pcb[2] = pcb[3] = pcb[4] = pcb[5] = pcb[6] = pcb[7] = 0xFF;
    uint16_t vr = static_cast<uint16_t>(r * 257u), vg = static_cast<uint16_t>(g * 257u);
    uint16_t vb = static_cast<uint16_t>(b * 257u), va = static_cast<uint16_t>(a * 257u);
    pcb[8]  = static_cast<uint8_t>(vr); pcb[9]  = static_cast<uint8_t>(vr >> 8);
    pcb[10] = static_cast<uint8_t>(vg); pcb[11] = static_cast<uint8_t>(vg >> 8);
    pcb[12] = static_cast<uint8_t>(vb); pcb[13] = static_cast<uint8_t>(vb >> 8);
    pcb[14] = static_cast<uint8_t>(va); pcb[15] = static_cast<uint8_t>(va >> 8);
}

static inline void transcode_dxt1_astc4x4(const uint8_t *cb, uint8_t *pcb) {
    uint16_t c0 = static_cast<uint16_t>(cb[0] | (cb[1] << 8));
    uint16_t c1 = static_cast<uint16_t>(cb[2] | (cb[3] << 8));
    uint8_t e0[3], e1[3];
    rgb565(c0, e0); rgb565(c1, e1);
    uint32_t idx = static_cast<uint32_t>(cb[4])
                 | (static_cast<uint32_t>(cb[5]) << 8)
                 | (static_cast<uint32_t>(cb[6]) << 16)
                 | (static_cast<uint32_t>(cb[7]) << 24);

    if (c0 > c1) {
        if (idx == 0u) { astc_void_extent(pcb, e0[0], e0[1], e0[2], 255); return; }
        if (idx == 0x55555555u) { astc_void_extent(pcb, e1[0], e1[1], e1[2], 255); return; }
        uint8_t r0 = e0[0], g0 = e0[1], b0 = e0[2];
        uint8_t r1 = e1[0], g1 = e1[1], b1 = e1[2];
        uint32_t lo_bits = idx & 0x55555555u;
        uint32_t hi_bits = (idx >> 1) & 0x55555555u;
        /* DXT1 index mapping: 0->0, 1->3, 2->1, 3->2; swapped: 0->3, 1->0, 2->2, 3->1 */
        uint32_t w;
        if (static_cast<uint32_t>(r0) + g0 + b0 > static_cast<uint32_t>(r1) + g1 + b1) {
            r0 = e1[0]; g0 = e1[1]; b0 = e1[2];
            r1 = e0[0]; g1 = e0[1]; b1 = e0[2];
            /* 00->11, 01->00, 10->10, 11->01 : lo' = ~(lo ^ hi), hi' = ~lo */
            uint32_t w_lo = (~(lo_bits ^ hi_bits)) & 0x55555555u;
            uint32_t w_hi = (~lo_bits) & 0x55555555u;
            w = w_lo | (w_hi << 1);
        } else {
            /* 00->00, 01->11, 10->01, 11->10 : lo' = lo ^ hi, hi' = lo */
            uint32_t w_lo = lo_bits ^ hi_bits;
            uint32_t w_hi = lo_bits;
            w = w_lo | (w_hi << 1);
        }
        /* Direct 64-bit little-endian ASTC header pack (bits 0..64) + zero bytes 9..11 */
        uint64_t hdr = 0x042ULL | (8ULL << 13)
                     | (static_cast<uint64_t>(r0) << 17) | (static_cast<uint64_t>(r1) << 25)
                     | (static_cast<uint64_t>(g0) << 33) | (static_cast<uint64_t>(g1) << 41)
                     | (static_cast<uint64_t>(b0) << 49) | (static_cast<uint64_t>(b1) << 57);
        std::memcpy(pcb, &hdr, 8);
        pcb[8]  = static_cast<uint8_t>(b1 >> 7);
        pcb[9]  = 0; pcb[10] = 0; pcb[11] = 0;
        pcb[15] = astc_bitrev8(static_cast<uint8_t>(w));
        pcb[14] = astc_bitrev8(static_cast<uint8_t>(w >> 8));
        pcb[13] = astc_bitrev8(static_cast<uint8_t>(w >> 16));
        pcb[12] = astc_bitrev8(static_cast<uint8_t>(w >> 24));
        return;
    }

    bool has_trans = ((idx & (idx >> 1)) & 0x55555555u) != 0u;
    if (!has_trans) {
        if (c0 == c1) { astc_void_extent(pcb, e0[0], e0[1], e0[2], 255); return; }
        uint8_t lut[4] = { 0, 2, 1, 0 };
        uint8_t r0 = e0[0], g0 = e0[1], b0 = e0[2];
        uint8_t r1 = e1[0], g1 = e1[1], b1 = e1[2];
        if (static_cast<uint32_t>(r0) + g0 + b0 > static_cast<uint32_t>(r1) + g1 + b1) {
            r0 = e1[0]; g0 = e1[1]; b0 = e1[2];
            r1 = e0[0]; g1 = e0[1]; b1 = e0[2];
            lut[0] = 2; lut[1] = 0; lut[2] = 1;
        }
        uint8_t wvals[16], wbuf[16] = {};
        for (int i = 0; i < 16; i++) wvals[i] = lut[(idx >> (2 * i)) & 3u];
        astc_encode_trits(wvals, 16, 0, wbuf, 0);
        for (int i = 0; i < 16; i++) pcb[i] = astc_bitrev8(wbuf[15 - i]);
        astc_write_bits(pcb, 0, 11, 0x051u);
        astc_write_bits(pcb, 11, 2, 0u);
        astc_write_bits(pcb, 13, 4, 8u);
        astc_write_bits(pcb, 17, 8, r0); astc_write_bits(pcb, 25, 8, r1);
        astc_write_bits(pcb, 33, 8, g0); astc_write_bits(pcb, 41, 8, g1);
        astc_write_bits(pcb, 49, 8, b0); astc_write_bits(pcb, 57, 8, b1);
        return;
    }

    if (idx == 0xFFFFFFFFu) { astc_void_extent(pcb, 0, 0, 0, 0); return; }
    uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
    uint8_t e2[3] = {
        static_cast<uint8_t>((e0[0] + e1[0]) >> 1),
        static_cast<uint8_t>((e0[1] + e1[1]) >> 1),
        static_cast<uint8_t>((e0[2] + e1[2]) >> 1),
    };
    uint32_t w = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t code = (idx >> (2 * i)) & 3u;
        if (code != 3u) {
            const uint8_t *cc = (code == 0u) ? e0 : (code == 1u ? e1 : e2);
            sr += cc[0]; sg += cc[1]; sb += cc[2]; cnt++;
            w |= 3u << (2 * i);
        }
    }
    uint8_t ar = cnt ? static_cast<uint8_t>((sr + (cnt >> 1)) / cnt) : 0u;
    uint8_t ag = cnt ? static_cast<uint8_t>((sg + (cnt >> 1)) / cnt) : 0u;
    uint8_t ab = cnt ? static_cast<uint8_t>((sb + (cnt >> 1)) / cnt) : 0u;
    std::memset(pcb, 0, 16);
    pcb[15] = astc_bitrev8(static_cast<uint8_t>(w));
    pcb[14] = astc_bitrev8(static_cast<uint8_t>(w >> 8));
    pcb[13] = astc_bitrev8(static_cast<uint8_t>(w >> 16));
    pcb[12] = astc_bitrev8(static_cast<uint8_t>(w >> 24));
    astc_write_bits(pcb, 0, 11, 0x042u);
    astc_write_bits(pcb, 13, 4, 12u);
    astc_write_bits(pcb, 17, 8, 0u); astc_write_bits(pcb, 25, 8, ar);
    astc_write_bits(pcb, 33, 8, 0u); astc_write_bits(pcb, 41, 8, ag);
    astc_write_bits(pcb, 49, 8, 0u); astc_write_bits(pcb, 57, 8, ab);
    astc_write_bits(pcb, 65, 8, 0u); astc_write_bits(pcb, 73, 8, 255u);
}

void transcode_rect_astc4x4(D3DFORMAT f, const BcLevel &lv, const RECT &r, uint8_t *host, INT host_pitch) {
    uint32_t bb = block_bytes(f);
    uint8_t *arena = vm_arena();
    for (LONG by = r.top; by < r.bottom; by += 4) {
        const uint8_t *src_row = arena + lv.guest + static_cast<uint32_t>(by / 4) * lv.pitch
                               + static_cast<uint32_t>(r.left / 4) * bb;
        uint8_t *dst_row = host + ((by - r.top) / 4) * host_pitch;
        for (LONG bx = r.left; bx < r.right; bx += 4) {
            transcode_dxt1_astc4x4(src_row, dst_row);
            src_row += bb;
            dst_row += 16;
        }
    }
}

/* ---- Hardware ETC2_R8G8B8A8 Transcoder for DXT2/3/4/5 ---- */

static const int8_t kEacMod[16][8] = {
    { -3, -6, -9, -15, 2, 5, 8, 14 }, { -3, -7,-10, -13, 2, 6, 9, 12 },
    { -2, -5, -8, -13, 1, 4, 7, 12 }, { -2, -4, -6, -13, 1, 3, 5, 12 },
    { -3, -6, -8, -12, 2, 5, 7, 11 }, { -3, -7, -9, -11, 2, 6, 8, 10 },
    { -4, -7, -8, -11, 3, 6, 7, 10 }, { -3, -5, -8, -11, 2, 4, 7, 10 },
    { -2, -6, -8, -10, 1, 5, 7,  9 }, { -2, -5, -8, -10, 1, 4, 7,  9 },
    { -2, -4, -8, -10, 1, 3, 7,  9 }, { -2, -5, -7, -10, 1, 4, 6,  9 },
    { -3, -4, -7, -10, 2, 3, 6,  9 }, { -1, -2, -3, -10, 0, 1, 2,  9 },
    { -4, -6, -8,  -9, 3, 5, 7,  8 }, { -3, -5, -7,  -9, 2, 4, 6,  8 },
};

static const int16_t kEtcMod[8][4] = {
    {  2,   8,  -2,   -8 }, {  5,  17,  -5,  -17 },
    {  9,  29,  -9,  -29 }, { 13,  42, -13,  -42 },
    { 18,  60, -18,  -60 }, { 24,  80, -24,  -80 },
    { 33, 106, -33, -106 }, { 47, 183, -47, -183 },
};

static const int16_t kEtcDist[8] = { 3, 6, 11, 16, 23, 32, 41, 64 };

static inline int ext4(int v) { return (v << 4) | v; }
static inline int ext5(int v) { return (v << 3) | (v >> 2); }
static inline int ext6(int v) { return (v << 2) | (v >> 4); }
static inline int ext7(int v) { return (v << 1) | (v >> 6); }
static inline int s3(int v)   { return v >= 4 ? v - 8 : v; }

static inline void write_be64(uint8_t *dst, uint32_t hi, uint32_t lo) {
    dst[0] = static_cast<uint8_t>(hi >> 24); dst[1] = static_cast<uint8_t>(hi >> 16);
    dst[2] = static_cast<uint8_t>(hi >> 8);  dst[3] = static_cast<uint8_t>(hi);
    dst[4] = static_cast<uint8_t>(lo >> 24); dst[5] = static_cast<uint8_t>(lo >> 16);
    dst[6] = static_cast<uint8_t>(lo >> 8);  dst[7] = static_cast<uint8_t>(lo);
}

static inline void encode_eac_alpha(const uint8_t alpha[16], uint8_t dst[8]) {
    uint8_t mn = alpha[0], mx = alpha[0];
    for (int i = 1; i < 16; i++) {
        if (alpha[i] < mn) mn = alpha[i];
        if (alpha[i] > mx) mx = alpha[i];
    }
    if (mn == mx) {
        dst[0] = mn;
        dst[1] = dst[2] = dst[3] = dst[4] = dst[5] = dst[6] = dst[7] = 0;
        return;
    }
    struct Cand { uint8_t tbl; int8_t lo, hi; };
    static const Cand kCands[4] = {
        {  8, -10,  9 }, { 1, -13, 12 }, { 0, -15, 14 }, { 15,  -9,  8 },
    };
    int span = static_cast<int>(mx) - static_cast<int>(mn);
    uint32_t best_err = 0xFFFFFFFFu;
    int best_base = 0, best_mult = 1, best_tbl = 0;
    uint64_t best_bits = 0;

    uint8_t cm[16];
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++)
            cm[x * 4 + y] = alpha[y * 4 + x];

    for (int ci = 0; ci < 4; ci++) {
        int tbl = kCands[ci].tbl;
        int lo = kCands[ci].lo, hi = kCands[ci].hi;
        int ts = hi - lo;
        int m0 = (span + (ts >> 1)) / ts;
        if (m0 < 1) m0 = 1;
        if (m0 > 15) m0 = 15;
        int m_hi = (m0 < 15) ? (m0 + 1) : m0;
        const int8_t *mod = kEacMod[tbl];

        for (int mult = m0; mult <= m_hi; mult++) {
            int base = clamp8((static_cast<int>(mn) + static_cast<int>(mx) - (lo + hi) * mult + 1) >> 1);
            int lut[8];
            for (int k = 0; k < 8; k++) lut[k] = clamp8(base + mod[k] * mult);
            uint32_t err = 0;
            uint64_t bits = 0;
            for (int p = 0; p < 16; p++) {
                int a = cm[p];
                int bk = 0, be = std::abs(a - lut[0]);
                for (int k = 1; k < 8; k++) {
                    int d = std::abs(a - lut[k]);
                    if (d < be) { be = d; bk = k; }
                }
                err += static_cast<uint32_t>(be * be);
                bits = (bits << 3) | static_cast<uint64_t>(bk);
                if (err >= best_err) break;
            }
            if (err < best_err) {
                best_err = err;
                best_base = base; best_mult = mult; best_tbl = tbl; best_bits = bits;
                if (err <= 16u) goto done_eac;
            }
        }
    }
done_eac:
    dst[0] = static_cast<uint8_t>(best_base);
    dst[1] = static_cast<uint8_t>((best_mult << 4) | best_tbl);
    dst[2] = static_cast<uint8_t>(best_bits >> 40);
    dst[3] = static_cast<uint8_t>(best_bits >> 32);
    dst[4] = static_cast<uint8_t>(best_bits >> 24);
    dst[5] = static_cast<uint8_t>(best_bits >> 16);
    dst[6] = static_cast<uint8_t>(best_bits >> 8);
    dst[7] = static_cast<uint8_t>(best_bits);
}

static inline void pack_etc2_planar(int ro6, int go7, int bo6,
                                    int rh6, int gh7, int bh6,
                                    int rv6, int gv7, int bv6,
                                    uint32_t &w_hi, uint32_t &w_lo) {
    uint32_t b31 = (s3(((ro6 & 3) << 1) | (go7 >> 6)) < 0) ? 1u : 0u;
    uint32_t b23 = (s3(((go7 & 3) << 1) | (bo6 >> 5)) < 0) ? 1u : 0u;
    int b_hi2 = (bo6 >> 3) & 3;
    int b_mid2 = (bo6 >> 1) & 3;
    uint32_t b15_13 = (b_hi2 + b_mid2 < 4) ? 0u : 7u;
    uint32_t b10    = (b_hi2 + b_mid2 < 4) ? 1u : 0u;
    w_hi = (b31 << 31) | (static_cast<uint32_t>(ro6) << 25) | (static_cast<uint32_t>(go7 >> 6) << 24)
         | (b23 << 23) | (static_cast<uint32_t>(go7 & 63) << 17) | (static_cast<uint32_t>(bo6 >> 5) << 16)
         | (b15_13 << 13) | (static_cast<uint32_t>((bo6 >> 3) & 3) << 11) | (b10 << 10) | (static_cast<uint32_t>(bo6 & 7) << 7)
         | (static_cast<uint32_t>(rh6 >> 1) << 2) | (1u << 1) | static_cast<uint32_t>(rh6 & 1);
    w_lo = (static_cast<uint32_t>(gh7) << 25) | (static_cast<uint32_t>(bh6) << 19) | (static_cast<uint32_t>(rv6) << 13)
         | (static_cast<uint32_t>(gv7) << 6) | static_cast<uint32_t>(bv6);
}

static inline void pack_etc2_t_mode(int r1, int g1, int b1, int r2, int g2, int b2,
                                    int di, const uint8_t codes[16],
                                    uint32_t &w_hi, uint32_t &w_lo) {
    int R1a = (r1 >> 2) & 3, R1b = r1 & 3;
    uint32_t b31_29 = (R1a + R1b < 4) ? 0u : 7u;
    uint32_t b26    = (R1a + R1b < 4) ? 1u : 0u;
    w_hi = (b31_29 << 29) | (static_cast<uint32_t>(R1a) << 27) | (b26 << 26) | (static_cast<uint32_t>(R1b) << 24)
         | (static_cast<uint32_t>(g1) << 20) | (static_cast<uint32_t>(b1) << 16) | (static_cast<uint32_t>(r2) << 12)
         | (static_cast<uint32_t>(g2) << 8) | (static_cast<uint32_t>(b2) << 4)
         | (static_cast<uint32_t>(di >> 1) << 2) | (1u << 1) | static_cast<uint32_t>(di & 1);
    uint32_t lo = 0;
    for (int x = 0; x < 4; x++) {
        for (int y = 0; y < 4; y++) {
            int p = x * 4 + y;
            uint32_t c = codes[y * 4 + x];
            lo |= ((c >> 1) << (16 + p)) | ((c & 1u) << p);
        }
    }
    w_lo = lo;
}

static inline bool pack_etc2_h_mode(int r1, int g1, int b1, int r2, int g2, int b2,
                                    int di, const uint8_t codes[16],
                                    uint32_t &w_hi, uint32_t &w_lo) {
    int val1 = (r1 << 8) | (g1 << 4) | b1;
    int val2 = (r2 << 8) | (g2 << 4) | b2;
    bool swapped = false;
    if ((val1 >= val2) != ((di & 1) != 0)) {
        if (val1 == val2) return false;
        int tr = r1, tg = g1, tb = b1;
        r1 = r2; g1 = g2; b1 = b2;
        r2 = tr; g2 = tg; b2 = tb;
        swapped = true;
    }
    uint32_t b31 = (s3(g1 >> 1) < 0) ? 1u : 0u;
    int g_lo2 = ((g1 & 1) << 1) | ((b1 >> 3) & 1);
    int b_mid2 = (b1 >> 1) & 3;
    uint32_t b23_21 = (g_lo2 + b_mid2 < 4) ? 0u : 7u;
    uint32_t b18    = (g_lo2 + b_mid2 < 4) ? 1u : 0u;
    w_hi = (b31 << 31) | (static_cast<uint32_t>(r1) << 27) | (static_cast<uint32_t>(g1 >> 1) << 24)
         | (b23_21 << 21) | (static_cast<uint32_t>(g1 & 1) << 20) | (static_cast<uint32_t>(b1 >> 3) << 19)
         | (b18 << 18) | (static_cast<uint32_t>(b1 & 7) << 15)
         | (static_cast<uint32_t>(r2) << 11) | (static_cast<uint32_t>(g2) << 7) | (static_cast<uint32_t>(b2) << 3)
         | (static_cast<uint32_t>(di >> 2) << 2) | (1u << 1) | (static_cast<uint32_t>(di >> 1) & 1u);
    uint32_t lo = 0;
    for (int x = 0; x < 4; x++) {
        for (int y = 0; y < 4; y++) {
            int p = x * 4 + y;
            uint32_t c = codes[y * 4 + x] ^ (swapped ? 2u : 0u);
            lo |= ((c >> 1) << (16 + p)) | ((c & 1u) << p);
        }
    }
    w_lo = lo;
    return true;
}

static inline void transcode_block_etc2_rgba8(D3DFORMAT f, const uint8_t *blk, uint8_t *dst) {
    uint8_t alpha[16];
    if (f == D3DFMT_DXT2 || f == D3DFMT_DXT3) {
        for (int i = 0; i < 8; i++) {
            uint8_t byte = blk[i];
            alpha[2 * i + 0] = static_cast<uint8_t>((byte & 15u) * 17u);
            alpha[2 * i + 1] = static_cast<uint8_t>((byte >> 4) * 17u);
        }
    } else {
        uint8_t a[8];
        uint32_t a0 = blk[0], a1 = blk[1];
        a[0] = static_cast<uint8_t>(a0); a[1] = static_cast<uint8_t>(a1);
        if (a0 > a1) {
            for (int i = 1; i < 7; i++) {
                uint32_t num = (7u - static_cast<uint32_t>(i)) * a0 + static_cast<uint32_t>(i) * a1;
                a[i + 1] = static_cast<uint8_t>((num * 0x92493u) >> 22);
            }
        } else {
            for (int i = 1; i < 5; i++) {
                uint32_t num = (5u - static_cast<uint32_t>(i)) * a0 + static_cast<uint32_t>(i) * a1;
                a[i + 1] = static_cast<uint8_t>((num * 0xCCCDu) >> 18);
            }
            a[6] = 0; a[7] = 255;
        }
        uint64_t abits = static_cast<uint64_t>(blk[2])
                       | (static_cast<uint64_t>(blk[3]) << 8)
                       | (static_cast<uint64_t>(blk[4]) << 16)
                       | (static_cast<uint64_t>(blk[5]) << 24)
                       | (static_cast<uint64_t>(blk[6]) << 32)
                       | (static_cast<uint64_t>(blk[7]) << 40);
        for (int i = 0; i < 16; i++) alpha[i] = a[(abits >> (3 * i)) & 7u];
    }
    encode_eac_alpha(alpha, dst);

    const uint8_t *cb = blk + 8;
    uint16_t c0 = static_cast<uint16_t>(cb[0] | (cb[1] << 8));
    uint16_t c1 = static_cast<uint16_t>(cb[2] | (cb[3] << 8));
    uint8_t col[4][3];
    rgb565(c0, col[0]); rgb565(c1, col[1]);
    uint32_t idx = static_cast<uint32_t>(cb[4])
                 | (static_cast<uint32_t>(cb[5]) << 8)
                 | (static_cast<uint32_t>(cb[6]) << 16)
                 | (static_cast<uint32_t>(cb[7]) << 24);

    if (c0 == c1 || idx == 0u || idx == 0x55555555u) {
        const uint8_t *ce = (idx == 0x55555555u) ? col[1] : col[0];
        int r6 = (ce[0] * 63 + 127) / 255;
        int g7 = (ce[1] * 127 + 127) / 255;
        int b6 = (ce[2] * 63 + 127) / 255;
        uint32_t wh, wl;
        pack_etc2_planar(r6, g7, b6, r6, g7, b6, r6, g7, b6, wh, wl);
        write_be64(dst + 8, wh, wl);
        return;
    }

    for (int k = 0; k < 3; k++) {
        col[2][k] = static_cast<uint8_t>(((2u * col[0][k] + col[1][k]) * 0xAAABu) >> 17);
        col[3][k] = static_cast<uint8_t>(((col[0][k] + 2u * col[1][k]) * 0xAAABu) >> 17);
    }
    uint8_t px[16][3];
    uint8_t px_ci[16];
    uint32_t hist[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < 16; i++) {
        uint8_t ci = static_cast<uint8_t>((idx >> (2 * i)) & 3u);
        px_ci[i] = ci;
        hist[ci]++;
        const uint8_t *cc = col[ci];
        px[i][0] = cc[0]; px[i][1] = cc[1]; px[i][2] = cc[2];
    }

    uint32_t best_err = 0xFFFFFFFFu;
    uint32_t best_hi = 0, best_lo = 0;

    {
        int O6[3], H6[3], V6[3], O8[3], H8[3], V8[3];
        for (int ch = 0; ch < 3; ch++) {
            int s0 = 0, sx = 0, sy = 0;
            for (int y = 0; y < 4; y++) {
                int wy = 2 * y - 3;
                for (int x = 0; x < 4; x++) {
                    int val = px[y * 4 + x][ch];
                    s0 += val;
                    sx += (2 * x - 3) * val;
                    sy += wy * val;
                }
            }
            int o = clamp8((10 * s0 - 6 * sx - 6 * sy + 80) / 160);
            int h = clamp8((10 * s0 + 10 * sx - 6 * sy + 80) / 160);
            int v = clamp8((10 * s0 - 6 * sx + 10 * sy + 80) / 160);
            if (ch == 1) {
                O6[ch] = (o * 127 + 127) / 255; H6[ch] = (h * 127 + 127) / 255; V6[ch] = (v * 127 + 127) / 255;
                O8[ch] = ext7(O6[ch]); H8[ch] = ext7(H6[ch]); V8[ch] = ext7(V6[ch]);
            } else {
                O6[ch] = (o * 63 + 127) / 255; H6[ch] = (h * 63 + 127) / 255; V6[ch] = (v * 63 + 127) / 255;
                O8[ch] = ext6(O6[ch]); H8[ch] = ext6(H6[ch]); V8[ch] = ext6(V6[ch]);
            }
        }
        uint32_t perr = 0;
        for (int y = 0; y < 4; y++) {
            for (int x = 0; x < 4; x++) {
                const uint8_t *p = px[y * 4 + x];
                for (int ch = 0; ch < 3; ch++) {
                    int pr = clamp8((x * (H8[ch] - O8[ch]) + y * (V8[ch] - O8[ch]) + 4 * O8[ch] + 2) >> 2);
                    int d = static_cast<int>(p[ch]) - pr;
                    perr += static_cast<uint32_t>(d * d);
                }
            }
        }
        best_err = perr;
        pack_etc2_planar(O6[0], O6[1], O6[2], H6[0], H6[1], H6[2], V6[0], V6[1], V6[2], best_hi, best_lo);
        if (best_err <= 64u) {
            write_be64(dst + 8, best_hi, best_lo);
            return;
        }
    }

    for (int flip = 0; flip < 2; flip++) {
        int mean[2][3] = {};
        uint8_t sub_xy[2][8][2];
        int cnt[2] = { 0, 0 };
        for (int y = 0; y < 4; y++) {
            for (int x = 0; x < 4; x++) {
                int s = flip ? (y >= 2) : (x >= 2);
                int k = cnt[s]++;
                sub_xy[s][k][0] = static_cast<uint8_t>(x);
                sub_xy[s][k][1] = static_cast<uint8_t>(y);
                const uint8_t *p = px[y * 4 + x];
                mean[s][0] += p[0]; mean[s][1] += p[1]; mean[s][2] += p[2];
            }
        }
        for (int s = 0; s < 2; s++)
            for (int ch = 0; ch < 3; ch++)
                mean[s][ch] = (mean[s][ch] + 4) >> 3;

        int r0_5 = (mean[0][0] * 31 + 127) / 255, g0_5 = (mean[0][1] * 31 + 127) / 255, b0_5 = (mean[0][2] * 31 + 127) / 255;
        int r1_5 = (mean[1][0] * 31 + 127) / 255, g1_5 = (mean[1][1] * 31 + 127) / 255, b1_5 = (mean[1][2] * 31 + 127) / 255;
        int dr = r1_5 - r0_5, dg = g1_5 - g0_5, db = b1_5 - b0_5;
        bool use_diff = (dr >= -4 && dr <= 3 && dg >= -4 && dg <= 3 && db >= -4 && db <= 3);
        int base[2][3];
        int r0_4 = 0, g0_4 = 0, b0_4 = 0, r1_4 = 0, g1_4 = 0, b1_4 = 0;
        if (use_diff) {
            base[0][0] = ext5(r0_5); base[0][1] = ext5(g0_5); base[0][2] = ext5(b0_5);
            base[1][0] = ext5(r1_5); base[1][1] = ext5(g1_5); base[1][2] = ext5(b1_5);
        } else {
            r0_4 = (mean[0][0] * 15 + 127) / 255; g0_4 = (mean[0][1] * 15 + 127) / 255; b0_4 = (mean[0][2] * 15 + 127) / 255;
            r1_4 = (mean[1][0] * 15 + 127) / 255; g1_4 = (mean[1][1] * 15 + 127) / 255; b1_4 = (mean[1][2] * 15 + 127) / 255;
            base[0][0] = ext4(r0_4); base[0][1] = ext4(g0_4); base[0][2] = ext4(b0_4);
            base[1][0] = ext4(r1_4); base[1][1] = ext4(g1_4); base[1][2] = ext4(b1_4);
        }

        uint32_t tot_err = 0, w_lo = 0;
        int tbls[2] = { 0, 0 };
        for (int s = 0; s < 2; s++) {
            /* Subblock contains pixels drawn from only the 4 unique DXT colors col[0..3] */
            uint32_t shist[4] = { 0, 0, 0, 0 };
            for (int i = 0; i < 8; i++) {
                shist[px_ci[sub_xy[s][i][1] * 4 + sub_xy[s][i][0]]]++;
            }
            uint32_t b_err = 0xFFFFFFFFu;
            int b_tbl = 0;
            uint8_t b_map[4] = {};
            int br = base[s][0], bg = base[s][1], bb = base[s][2];
            for (int t = 0; t < 8; t++) {
                int pal[4][3];
                for (int k = 0; k < 4; k++) {
                    int m = kEtcMod[t][k];
                    pal[k][0] = clamp8(br + m); pal[k][1] = clamp8(bg + m); pal[k][2] = clamp8(bb + m);
                }
                uint32_t esum = 0;
                uint8_t cmap[4];
                for (int ci = 0; ci < 4; ci++) {
                    if (!shist[ci]) { cmap[ci] = 0; continue; }
                    const uint8_t *p = col[ci];
                    uint32_t be = 0xFFFFFFFFu; uint8_t bc = 0;
                    for (int k = 0; k < 4; k++) {
                        int d0 = static_cast<int>(p[0]) - pal[k][0];
                        int d1 = static_cast<int>(p[1]) - pal[k][1];
                        int d2 = static_cast<int>(p[2]) - pal[k][2];
                        uint32_t e = static_cast<uint32_t>(d0 * d0 + d1 * d1 + d2 * d2);
                        if (e < be) { be = e; bc = static_cast<uint8_t>(k); }
                    }
                    esum += be * shist[ci];
                    cmap[ci] = bc;
                    if (esum >= b_err) break;
                }
                if (esum < b_err) {
                    b_err = esum; b_tbl = t;
                    b_map[0] = cmap[0]; b_map[1] = cmap[1]; b_map[2] = cmap[2]; b_map[3] = cmap[3];
                }
            }
            tot_err += b_err;
            tbls[s] = b_tbl;
            if (tot_err >= best_err) break;
            for (int i = 0; i < 8; i++) {
                int sx = sub_xy[s][i][0], sy = sub_xy[s][i][1];
                int p = sx * 4 + sy;
                uint32_t c = b_map[px_ci[sy * 4 + sx]];
                w_lo |= ((c >> 1) << (16 + p)) | ((c & 1u) << p);
            }
        }
        if (tot_err < best_err) {
            best_err = tot_err;
            if (use_diff) {
                best_hi = (static_cast<uint32_t>(r0_5) << 27) | (static_cast<uint32_t>(dr & 7) << 24)
                        | (static_cast<uint32_t>(g0_5) << 19) | (static_cast<uint32_t>(dg & 7) << 16)
                        | (static_cast<uint32_t>(b0_5) << 11) | (static_cast<uint32_t>(db & 7) << 8)
                        | (static_cast<uint32_t>(tbls[0]) << 5) | (static_cast<uint32_t>(tbls[1]) << 2)
                        | (1u << 1) | static_cast<uint32_t>(flip);
            } else {
                best_hi = (static_cast<uint32_t>(r0_4) << 28) | (static_cast<uint32_t>(r1_4) << 24)
                        | (static_cast<uint32_t>(g0_4) << 20) | (static_cast<uint32_t>(g1_4) << 16)
                        | (static_cast<uint32_t>(b0_4) << 12) | (static_cast<uint32_t>(b1_4) << 8)
                        | (static_cast<uint32_t>(tbls[0]) << 5) | (static_cast<uint32_t>(tbls[1]) << 2)
                        | static_cast<uint32_t>(flip);
            }
            best_lo = w_lo;
        }
    }

    if (best_err > 256u) {
        int cA[3] = { (col[0][0] * 15 + 127) / 255, (col[0][1] * 15 + 127) / 255, (col[0][2] * 15 + 127) / 255 };
        int cB[3] = { (col[1][0] * 15 + 127) / 255, (col[1][1] * 15 + 127) / 255, (col[1][2] * 15 + 127) / 255 };
        int eA[3] = { ext4(cA[0]), ext4(cA[1]), ext4(cA[2]) };
        int eB[3] = { ext4(cB[0]), ext4(cB[1]), ext4(cB[2]) };

        for (int ord = 0; ord < 2; ord++) {
            const int *p0 = ord ? cB : cA, *p1 = ord ? cA : cB;
            const int *q0 = ord ? eB : eA, *q1 = ord ? eA : eB;
            for (int di = 0; di < 8; di++) {
                int d = kEtcDist[di];
                int pal[4][3] = {
                    { q0[0], q0[1], q0[2] },
                    { clamp8(q1[0] + d), clamp8(q1[1] + d), clamp8(q1[2] + d) },
                    { q1[0], q1[1], q1[2] },
                    { clamp8(q1[0] - d), clamp8(q1[1] - d), clamp8(q1[2] - d) },
                };
                uint32_t esum = 0; uint8_t cmap[4];
                for (int ci = 0; ci < 4; ci++) {
                    if (!hist[ci]) { cmap[ci] = 0; continue; }
                    uint32_t be = 0xFFFFFFFFu; uint8_t bc = 0;
                    for (int k = 0; k < 4; k++) {
                        int d0 = static_cast<int>(col[ci][0]) - pal[k][0];
                        int d1 = static_cast<int>(col[ci][1]) - pal[k][1];
                        int d2 = static_cast<int>(col[ci][2]) - pal[k][2];
                        uint32_t e = static_cast<uint32_t>(d0 * d0 + d1 * d1 + d2 * d2);
                        if (e < be) { be = e; bc = static_cast<uint8_t>(k); }
                    }
                    esum += be * hist[ci]; cmap[ci] = bc;
                    if (esum >= best_err) break;
                }
                if (esum < best_err) {
                    uint8_t codes[16];
                    for (int i = 0; i < 16; i++) codes[i] = cmap[px_ci[i]];
                    best_err = esum;
                    pack_etc2_t_mode(p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], di, codes, best_hi, best_lo);
                }
            }
        }
        for (int di = 0; di < 8; di++) {
            int d = kEtcDist[di];
            int pal[4][3] = {
                { clamp8(eA[0] + d), clamp8(eA[1] + d), clamp8(eA[2] + d) },
                { clamp8(eA[0] - d), clamp8(eA[1] - d), clamp8(eA[2] - d) },
                { clamp8(eB[0] + d), clamp8(eB[1] + d), clamp8(eB[2] + d) },
                { clamp8(eB[0] - d), clamp8(eB[1] - d), clamp8(eB[2] - d) },
            };
            uint32_t esum = 0; uint8_t cmap[4];
            for (int ci = 0; ci < 4; ci++) {
                if (!hist[ci]) { cmap[ci] = 0; continue; }
                uint32_t be = 0xFFFFFFFFu; uint8_t bc = 0;
                for (int k = 0; k < 4; k++) {
                    int d0 = static_cast<int>(col[ci][0]) - pal[k][0];
                    int d1 = static_cast<int>(col[ci][1]) - pal[k][1];
                    int d2 = static_cast<int>(col[ci][2]) - pal[k][2];
                    uint32_t e = static_cast<uint32_t>(d0 * d0 + d1 * d1 + d2 * d2);
                    if (e < be) { be = e; bc = static_cast<uint8_t>(k); }
                }
                esum += be * hist[ci]; cmap[ci] = bc;
                if (esum >= best_err) break;
            }
            if (esum < best_err) {
                uint8_t codes[16];
                for (int i = 0; i < 16; i++) codes[i] = cmap[px_ci[i]];
                uint32_t cand_hi, cand_lo;
                if (pack_etc2_h_mode(cA[0], cA[1], cA[2], cB[0], cB[1], cB[2], di, codes, cand_hi, cand_lo)) {
                    best_err = esum;
                    best_hi = cand_hi; best_lo = cand_lo;
                }
            }
        }
    }

    write_be64(dst + 8, best_hi, best_lo);
}

void transcode_rect_etc2_rgba8(D3DFORMAT f, const BcLevel &lv, const RECT &r, uint8_t *host, INT host_pitch) {
    uint32_t bb = block_bytes(f);
    uint8_t *arena = vm_arena();
    for (LONG by = r.top; by < r.bottom; by += 4) {
        const uint8_t *src_row = arena + lv.guest + static_cast<uint32_t>(by / 4) * lv.pitch
                               + static_cast<uint32_t>(r.left / 4) * bb;
        uint8_t *dst_row = host + ((by - r.top) / 4) * host_pitch;
        for (LONG bx = r.left; bx < r.right; bx += 4) {
            transcode_block_etc2_rgba8(f, src_row, dst_row);
            src_row += bb;
            dst_row += 16;
        }
    }
}

bool bc_emulating_dev(IDirect3DDevice9 *d) {
    if (!g_decided && d) {
        IDirect3D9 *d3d = nullptr;
        d->GetDirect3D(&d3d);
        bc_emulating(d3d);
        if (d3d) d3d->Release();
    }
    return g_emulate;
}

BcHostMode choose_bc_mode(D3DFORMAT fmt, DWORD usage) {
    if ((usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_AUTOGENMIPMAP)) != 0u)
        return BC_RGBA8;
    if (fmt == D3DFMT_DXT1)
        return g_use_astc ? BC_ASTC4 : BC_RGBA8;
    return g_use_etc2 ? BC_ETC2_RGBA8 : BC_RGBA8;
}

D3DFORMAT host_d3dfmt(BcHostMode m) {
    if (m == BC_ASTC4)      return D3DFMT_AST4;
    if (m == BC_ETC2_RGBA8) return D3DFMT_ETC8;
    return D3DFMT_A8R8G8B8;
}

D3DFORMAT bc_format(void *tex) {
    if (!g_emulate) return D3DFMT_UNKNOWN;
    std::lock_guard<std::mutex> l(g_bc_lock);
    auto it = g_tex.find(tex);
    return (it == g_tex.end()) ? D3DFMT_UNKNOWN : it->second.fmt;
}

void write_surface_desc32(uint32_t dst_va, const D3DSURFACE_DESC &d, D3DFORMAT fmt_override) {
    if (!dst_va) return;
    vm_w32(dst_va +  0u, fmt_override ? static_cast<uint32_t>(fmt_override) : static_cast<uint32_t>(d.Format));
    vm_w32(dst_va +  4u, static_cast<uint32_t>(d.Type));
    vm_w32(dst_va +  8u, d.Usage);
    vm_w32(dst_va + 12u, static_cast<uint32_t>(d.Pool));
    vm_w32(dst_va + 16u, static_cast<uint32_t>(d.MultiSampleType));
    vm_w32(dst_va + 20u, d.MultiSampleQuality);
    vm_w32(dst_va + 24u, d.Width);
    vm_w32(dst_va + 28u, d.Height);
}

} // namespace

bool bc_emulating(IDirect3D9 *d3d) {
    if (!g_decided && d3d) {
        g_decided = true;
        const char *e = std::getenv("LB3_BCEMU");
        if (!e) e = std::getenv("LB_BCEMU");
        if (e) {
            g_emulate = (std::atoi(e) != 0);
        } else {
            g_emulate = FAILED(d3d->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0,
                                                      D3DRTYPE_TEXTURE, D3DFMT_DXT1));
        }
        if (g_emulate) {
            bool hw_disabled = false;
            const char *ae = std::getenv("LB3_ASTC");
            if (!ae) ae = std::getenv("LB_ASTC");
            if (ae && std::atoi(ae) == 0) hw_disabled = true;
            if (!hw_disabled) {
                auto check_fmt = [&](D3DFORMAT fmt) {
                    bool ok2d   = SUCCEEDED(d3d->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0,
                                                                   D3DRTYPE_TEXTURE, fmt));
                    bool okSrgb = SUCCEEDED(d3d->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                                                   D3DUSAGE_QUERY_SRGBREAD, D3DRTYPE_TEXTURE, fmt));
                    bool okCube = SUCCEEDED(d3d->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0,
                                                                   D3DRTYPE_CUBETEXTURE, fmt));
                    return ok2d && okSrgb && okCube;
                };
                g_use_astc = check_fmt(D3DFMT_AST4);
                g_use_etc2 = check_fmt(D3DFMT_ETC8);
            }
        }
        VM_LOG("D3D9 BC emulation %s (DXT1=%s, DXT2-5=%s)", g_emulate ? "ON" : "OFF",
               g_use_astc ? "ASTC4x4" : "RGBA8", g_use_etc2 ? "ETC2_RGBA8" : "RGBA8");
    }
    return g_emulate;
}

void bc_forget(void *obj) {
    if (!g_emulate || !obj) return;
    std::lock_guard<std::mutex> l(g_bc_lock);
    if (g_tex.erase(obj)) {
        for (auto it = g_levels.begin(); it != g_levels.end();) {
            if (it->first.first == obj) {
                vm_heap_free(it->second.guest);
                it = g_levels.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = g_locks.begin(); it != g_locks.end();) {
            if (it->first.first == obj) it = g_locks.erase(it);
            else ++it;
        }
        for (auto it = g_surf.begin(); it != g_surf.end();) {
            if (it->second.tex == obj) it = g_surf.erase(it);
            else ++it;
        }
    }
    g_surf.erase(obj);
}

bool bc_lock(void *tex, uint32_t sub, uint32_t w, uint32_t h,
             const RECT *r, DWORD flags, uint32_t out_locked_rect_va,
             const std::function<HRESULT(D3DLOCKED_RECT *, const RECT *)> &lock_fn,
             HRESULT *hr_out) {
    D3DFORMAT f = bc_format(tex);
    if (!f) return false;

    RECT rr = r ? *r : RECT{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    rr.left &= ~3;
    rr.top  &= ~3;
    D3DLOCKED_RECT lr{};
    *hr_out = lock_fn(&lr, &rr);
    if (FAILED(*hr_out)) {
        if (out_locked_rect_va) {
            vm_w32(out_locked_rect_va + 0u, 0u);
            vm_w32(out_locked_rect_va + 4u, 0u);
        }
        return true;
    }

    std::lock_guard<std::mutex> l(g_bc_lock);
    auto key = std::make_pair(tex, sub);
    auto it = g_levels.find(key);
    if (it == g_levels.end()) {
        BcLevel lv;
        lv.pitch = ((w + 3u) / 4u) * block_bytes(f);
        lv.rows  = (h + 3u) / 4u;
        uint32_t alloc_sz = lv.pitch * lv.rows + 16u;
        lv.guest = vm_heap_alloc(alloc_sz, true);
        if (!lv.guest)
            vm_panic("bc_lock: out of guest heap memory (%u bytes)", alloc_sz);
        it = g_levels.emplace(key, lv).first;
    }
    g_locks[key] = BcLock{ static_cast<uint8_t *>(lr.pBits), lr.Pitch, rr };
    if (out_locked_rect_va) {
        vm_w32(out_locked_rect_va + 0u, it->second.pitch);
        uint32_t bits_va = it->second.guest
                         + static_cast<uint32_t>(rr.top / 4) * it->second.pitch
                         + static_cast<uint32_t>(rr.left / 4) * block_bytes(f);
        vm_w32(out_locked_rect_va + 4u, bits_va);
    }
    (void)flags;
    return true;
}

bool bc_unlock(void *tex, uint32_t sub) {
    if (!g_emulate) return false;
    D3DFORMAT f;
    BcHostMode mode;
    BcLevel lv;
    BcLock lk_copy;
    {
        std::lock_guard<std::mutex> l(g_bc_lock);
        auto tit = g_tex.find(tex);
        if (tit == g_tex.end()) return false;
        f = tit->second.fmt;
        mode = tit->second.mode;
        auto key = std::make_pair(tex, sub);
        auto lk = g_locks.find(key);
        if (lk == g_locks.end()) return true;
        lv = g_levels[key];
        lk_copy = lk->second;
        g_locks.erase(lk);
    }

    if (mode == BC_ASTC4)
        transcode_rect_astc4x4(f, lv, lk_copy.r, lk_copy.host, lk_copy.host_pitch);
    else if (mode == BC_ETC2_RGBA8)
        transcode_rect_etc2_rgba8(f, lv, lk_copy.r, lk_copy.host, lk_copy.host_pitch);
    else
        decode_rect(f, lv, lk_copy.r, lk_copy.host, lk_copy.host_pitch);

    return true;
}

bool bc_surface_target(void *surf, void **tex_out, uint32_t *sub_out) {
    if (!g_emulate || !surf) return false;
    std::lock_guard<std::mutex> l(g_bc_lock);
    auto it = g_surf.find(surf);
    if (it == g_surf.end()) return false;
    *tex_out = it->second.tex;
    *sub_out = it->second.sub;
    return true;
}

/* ---- D3D9 COM Hooks integrated with BC Emulation ---- */

void d3d9_hook_IDirect3D9_CheckDeviceFormat(X86Ctx *ctx) {
    auto *d3d = com_unwrap_as<IDirect3D9>(vm_arg(ctx, 0));
    if (!d3d) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 7u); return; }

    UINT            adapter  = vm_arg(ctx, 1);
    D3DDEVTYPE      devtype  = static_cast<D3DDEVTYPE>(vm_arg(ctx, 2));
    D3DFORMAT       adp_fmt  = static_cast<D3DFORMAT>(vm_arg(ctx, 3));
    DWORD           usage    = vm_arg(ctx, 4);
    D3DRESOURCETYPE rtype    = static_cast<D3DRESOURCETYPE>(vm_arg(ctx, 5));
    D3DFORMAT       chk_fmt  = static_cast<D3DFORMAT>(vm_arg(ctx, 6));

    const DWORD query_ok = D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_FILTER | D3DUSAGE_QUERY_WRAPANDMIP;
    if (is_dxt(chk_fmt) && (usage & ~query_ok) == 0u
        && (rtype == D3DRTYPE_TEXTURE || rtype == D3DRTYPE_CUBETEXTURE)
        && bc_emulating(d3d)) {
        vm_ret_stdcall(ctx, static_cast<uint32_t>(D3D_OK), 7u);
        return;
    }

    HRESULT hr = d3d->CheckDeviceFormat(adapter, devtype, adp_fmt, usage, rtype, chk_fmt);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 7u);
}

void d3d9_hook_IDirect3DDevice9_CreateTexture(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 9u); return; }

    UINT      w       = vm_arg(ctx, 1);
    UINT      h       = vm_arg(ctx, 2);
    UINT      levels  = vm_arg(ctx, 3);
    DWORD     usage   = vm_arg(ctx, 4);
    D3DFORMAT fmt     = static_cast<D3DFORMAT>(vm_arg(ctx, 5));
    D3DPOOL   pool    = static_cast<D3DPOOL>(vm_arg(ctx, 6));
    uint32_t  out_va  = vm_arg(ctx, 7);
    /* arg 8: pSharedHandle (always nullptr on 32->64 bridge) */

    bool emu = is_dxt(fmt) && bc_emulating_dev(dev);
    BcHostMode mode = emu ? choose_bc_mode(fmt, usage) : BC_RGBA8;
    IDirect3DTexture9 *tex = nullptr;
    HRESULT hr = dev->CreateTexture(w, h, levels, usage,
                                    emu ? host_d3dfmt(mode) : fmt,
                                    pool, &tex, nullptr);
    if (FAILED(hr) && emu && mode != BC_RGBA8) {
        mode = BC_RGBA8;
        hr = dev->CreateTexture(w, h, levels, usage, D3DFMT_A8R8G8B8, pool, &tex, nullptr);
    }
    if (SUCCEEDED(hr) && emu && tex) {
        std::lock_guard<std::mutex> l(g_bc_lock);
        g_tex[tex] = BcTex{ fmt, mode };
    }
    if (out_va)
        vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(tex, D3D9_IFACE_IDirect3DTexture9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 9u);
}

void d3d9_hook_IDirect3DDevice9_CreateCubeTexture(X86Ctx *ctx) {
    auto *dev = com_unwrap_as<IDirect3DDevice9>(vm_arg(ctx, 0));
    if (!dev) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 8u); return; }

    UINT      edge    = vm_arg(ctx, 1);
    UINT      levels  = vm_arg(ctx, 2);
    DWORD     usage   = vm_arg(ctx, 3);
    D3DFORMAT fmt     = static_cast<D3DFORMAT>(vm_arg(ctx, 4));
    D3DPOOL   pool    = static_cast<D3DPOOL>(vm_arg(ctx, 5));
    uint32_t  out_va  = vm_arg(ctx, 6);
    /* arg 7: pSharedHandle */

    bool emu = is_dxt(fmt) && bc_emulating_dev(dev);
    BcHostMode mode = emu ? choose_bc_mode(fmt, usage) : BC_RGBA8;
    IDirect3DCubeTexture9 *tex = nullptr;
    HRESULT hr = dev->CreateCubeTexture(edge, levels, usage,
                                        emu ? host_d3dfmt(mode) : fmt,
                                        pool, &tex, nullptr);
    if (FAILED(hr) && emu && mode != BC_RGBA8) {
        mode = BC_RGBA8;
        hr = dev->CreateCubeTexture(edge, levels, usage, D3DFMT_A8R8G8B8, pool, &tex, nullptr);
    }
    if (SUCCEEDED(hr) && emu && tex) {
        std::lock_guard<std::mutex> l(g_bc_lock);
        g_tex[tex] = BcTex{ fmt, mode };
    }
    if (out_va)
        vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(tex, D3D9_IFACE_IDirect3DCubeTexture9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 8u);
}

void d3d9_hook_IDirect3DTexture9_GetLevelDesc(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    D3DSURFACE_DESC d{};
    HRESULT hr = t->GetLevelDesc(vm_arg(ctx, 1), &d);
    if (SUCCEEDED(hr))
        write_surface_desc32(vm_arg(ctx, 2), d, bc_format(t));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DCubeTexture9_GetLevelDesc(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DCubeTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    D3DSURFACE_DESC d{};
    HRESULT hr = t->GetLevelDesc(vm_arg(ctx, 1), &d);
    if (SUCCEEDED(hr))
        write_surface_desc32(vm_arg(ctx, 2), d, bc_format(t));
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DSurface9_GetDesc(X86Ctx *ctx) {
    auto *s = com_unwrap_as<IDirect3DSurface9>(vm_arg(ctx, 0));
    if (!s) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 2u); return; }
    D3DSURFACE_DESC d{};
    HRESULT hr = s->GetDesc(&d);
    D3DFORMAT f = D3DFMT_UNKNOWN;
    if (SUCCEEDED(hr) && g_emulate) {
        std::lock_guard<std::mutex> l(g_bc_lock);
        auto it = g_surf.find(s);
        if (it != g_surf.end()) {
            auto t = g_tex.find(it->second.tex);
            if (t != g_tex.end()) f = t->second.fmt;
        }
    }
    if (SUCCEEDED(hr))
        write_surface_desc32(vm_arg(ctx, 1), d, f);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 2u);
}

void d3d9_hook_IDirect3DTexture9_GetSurfaceLevel(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 3u); return; }
    UINT level = vm_arg(ctx, 1);
    uint32_t out_va = vm_arg(ctx, 2);
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = t->GetSurfaceLevel(level, &s);
    if (SUCCEEDED(hr) && s && bc_format(t)) {
        std::lock_guard<std::mutex> l(g_bc_lock);
        g_surf[s] = BcSurf{ t, level };
    }
    if (out_va)
        vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 3u);
}

void d3d9_hook_IDirect3DCubeTexture9_GetCubeMapSurface(X86Ctx *ctx) {
    auto *t = com_unwrap_as<IDirect3DCubeTexture9>(vm_arg(ctx, 0));
    if (!t) { vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), 4u); return; }
    UINT face  = vm_arg(ctx, 1);
    UINT level = vm_arg(ctx, 2);
    uint32_t out_va = vm_arg(ctx, 3);
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = t->GetCubeMapSurface(static_cast<D3DCUBEMAP_FACES>(face), level, &s);
    if (SUCCEEDED(hr) && s && bc_format(t)) {
        std::lock_guard<std::mutex> l(g_bc_lock);
        g_surf[s] = BcSurf{ t, (face << 16) | level };
    }
    if (out_va)
        vm_w32(out_va, SUCCEEDED(hr) ? com_wrap(s, D3D9_IFACE_IDirect3DSurface9) : 0u);
    vm_ret_stdcall(ctx, static_cast<uint32_t>(hr), 4u);
}
