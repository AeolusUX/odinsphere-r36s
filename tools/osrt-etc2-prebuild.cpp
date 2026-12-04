// SPDX-License-Identifier: GPL-3.0-or-later
// Builds the ETC2 texture cache straight from the game's CPK archives, before
// the first launch. Each FTX file holds Vita GXT textures; the BC1-3 swizzled
// single-level ones are the textures the runtime looks up in the cache, keyed
// by a hash of the same bytes the game later hands to the GPU.
#include "etc2_cache.h"

#include <Etc.h>
#include <EtcErrorMetric.h>
#include <ProcessRGB.hpp>
#include <Decode.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace dcgxm;

static uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return uint16_t(p[0] << 8 | p[1]); }
static uint64_t be64(const uint8_t *p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
static uint32_t le32(const uint8_t *p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
static uint16_t le16(const uint8_t *p) { uint16_t v; std::memcpy(&v, p, 2); return v; }

// ---- CRI @UTF tables -------------------------------------------------------
using Row = std::map<std::string, uint64_t>;
using Names = std::map<std::string, std::string>;

static bool utf_table(std::vector<uint8_t> b, std::vector<Row> &rows, std::vector<Names> &strs) {
    if (b.size() < 0x20)
        return false;
    if (std::memcmp(b.data(), "@UTF", 4)) {
        uint32_t m = 0x655f;
        for (auto &c : b) { c ^= uint8_t(m); m *= 0x4115; }
        if (std::memcmp(b.data(), "@UTF", 4))
            return false;
    }
    const uint8_t *d = b.data();
    const uint32_t rows_off = be32(d + 8), str_off = be32(d + 12);
    const uint16_t ncol = be16(d + 24), rowlen = be16(d + 26);
    const uint32_t nrows = be32(d + 28);
    const size_t base = 8;
    auto str = [&](uint32_t o) {
        const size_t s = base + str_off + o;
        if (s >= b.size()) return std::string();
        return std::string(reinterpret_cast<const char *>(d + s), strnlen(reinterpret_cast<const char *>(d + s), b.size() - s));
    };
    static const int size_of[] = {1, 1, 2, 2, 4, 4, 8, 8, 4, 0, 4, 8};
    struct Col { std::string name; int st, ty; uint64_t val; std::string sval; };
    std::vector<Col> cols;
    size_t p = 0x20;
    auto read = [&](int ty, size_t at, uint64_t &v, std::string &s) {
        switch (ty) {
        case 0: case 1: v = d[at]; break;
        case 2: case 3: v = be16(d + at); break;
        case 4: case 5: case 8: v = be32(d + at); break;
        case 6: case 7: v = be64(d + at); break;
        case 0xa: s = str(be32(d + at)); break;
        default: break;
        }
    };
    for (unsigned i = 0; i < ncol; ++i) {
        Col c;
        const uint8_t fl = d[p++];
        c.name = str(be32(d + p)); p += 4;
        c.st = fl & 0xf0; c.ty = fl & 0xf; c.val = 0;
        if (c.ty > 0xb) return false;
        if (c.st == 0x30) { read(c.ty, p, c.val, c.sval); p += size_of[c.ty]; }
        cols.push_back(c);
    }
    for (uint32_t r = 0; r < nrows; ++r) {
        size_t q = base + rows_off + size_t(r) * rowlen;
        Row row; Names names;
        for (auto &c : cols) {
            uint64_t v = c.val; std::string s = c.sval;
            if (c.st == 0x50) { read(c.ty, q, v, s); q += size_of[c.ty]; }
            else if (c.st != 0x30) continue;
            if (c.ty == 0xa) names[c.name] = s; else row[c.name] = v;
        }
        rows.push_back(row); strs.push_back(names);
    }
    return true;
}

// ---- CRILAYLA --------------------------------------------------------------
static bool crilayla(const std::vector<uint8_t> &src, std::vector<uint8_t> &out) {
    if (src.size() < 0x10 || std::memcmp(src.data(), "CRILAYLA", 8)) { out = src; return true; }
    const uint32_t usize = le32(&src[8]), hoff = le32(&src[12]);
    if (size_t(0x10) + hoff + 0x100 > src.size()) return false;
    out.assign(size_t(usize) + 0x100, 0);
    std::memcpy(out.data(), &src[0x10 + hoff], 0x100);
    long pos = long(0x10 + hoff) - 1;
    uint32_t pool = 0; int left = 0;
    auto bits = [&](int n) -> uint32_t {
        uint32_t v = 0;
        while (n) {
            if (!left) { if (pos < 0) return v; pool = src[size_t(pos--)]; left = 8; }
            const int take = std::min(left, n);
            v = (v << take) | ((pool >> (left - take)) & ((1u << take) - 1));
            left -= take; n -= take;
        }
        return v;
    };
    const size_t end = 0x100 + size_t(usize) - 1;
    size_t done = 0;
    static const int vle[] = {2, 3, 5, 8};
    while (done < usize) {
        if (bits(1)) {
            size_t ref = end - done + bits(13) + 3;
            size_t len = 3;
            bool more = true;
            for (int w : vle) {
                const uint32_t t = bits(w); len += t;
                if (t != (1u << w) - 1) { more = false; break; }
            }
            if (more)
                for (;;) { const uint32_t t = bits(8); len += t; if (t != 255) break; }
            for (size_t i = 0; i < len && done < usize; ++i) {
                if (ref >= out.size()) return false;
                out[end - done] = out[ref]; --ref; ++done;
            }
        } else {
            out[end - done] = uint8_t(bits(8)); ++done;
        }
    }
    return true;
}

// ---- texture keys and decoding, matching the runtime ----------------------
static uint64_t hash_memory(const uint8_t *p, size_t size) {
    uint32_t a = 0x9E3779B9u, b = 0x85EBCA6Bu;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        a = (a ^ le32(p + i)) * 0x01000193u;
        b = (b ^ le32(p + i + 4)) * 0x5BD1E995u;
        a = (a << 13) | (a >> 19);
    }
    for (; i < size; i++)
        a = (a ^ p[i]) * 0x01000193u;
    return (uint64_t(a) << 32) | (b ^ uint32_t(size));
}

static void bc_block(const uint8_t *b, int fmt, uint32_t px[16]) {
    const uint8_t *c = fmt == 1 ? b : b + 8;
    const uint32_t n0 = c[0] | (c[1] << 8), n1 = c[2] | (c[3] << 8);
    uint32_t r0 = (n0 & 0xF800) >> 8, g0 = (n0 & 0x07E0) >> 3, b0 = (n0 & 0x001F) << 3;
    uint32_t r1 = (n1 & 0xF800) >> 8, g1 = (n1 & 0x07E0) >> 3, b1 = (n1 & 0x001F) << 3;
    r0 = (r0 | (r0 >> 5)) & 0xFF; r1 = (r1 | (r1 >> 5)) & 0xFF;
    g0 = (g0 | (g0 >> 6)) & 0xFF; g1 = (g1 | (g1 >> 6)) & 0xFF;
    b0 = (b0 | (b0 >> 5)) & 0xFF; b1 = (b1 | (b1 >> 5)) & 0xFF;
    uint32_t pal[4];
    pal[0] = 0xFF000000u | (b0 << 16) | (g0 << 8) | r0;
    pal[1] = 0xFF000000u | (b1 << 16) | (g1 << 8) | r1;
    if (n0 > n1) {
        pal[2] = 0xFF000000u | (((2 * b0 + b1 + 1) / 3) << 16) | (((2 * g0 + g1 + 1) / 3) << 8) | ((2 * r0 + r1 + 1) / 3);
        pal[3] = 0xFF000000u | (((2 * b1 + b0 + 1) / 3) << 16) | (((2 * g1 + g0 + 1) / 3) << 8) | ((2 * r1 + r0 + 1) / 3);
    } else {
        pal[2] = 0xFF000000u | (((b0 + b1) / 2) << 16) | (((g0 + g1) / 2) << 8) | ((r0 + r1) / 2);
        pal[3] = 0;
    }
    const uint32_t idx = le32(c + 4);
    for (int i = 0; i < 16; i++)
        px[i] = pal[(idx >> (2 * i)) & 3];
    if (fmt == 2) {
        for (int i = 0; i < 8; i++) {
            const uint32_t lo = b[i] & 0x0F, hi = b[i] >> 4;
            px[2 * i] = (px[2 * i] & 0x00FFFFFF) | ((lo | (lo << 4)) << 24);
            px[2 * i + 1] = (px[2 * i + 1] & 0x00FFFFFF) | ((hi | (hi << 4)) << 24);
        }
    } else if (fmt == 3) {
        const uint32_t a0 = b[0], a1 = b[1];
        uint32_t a[8] = {a0, a1};
        if (a0 > a1) {
            for (int k = 1; k <= 6; k++) a[k + 1] = ((7 - k) * a0 + k * a1 + 3) / 7;
        } else {
            for (int k = 1; k <= 4; k++) a[k + 1] = ((5 - k) * a0 + k * a1 + 2) / 5;
            a[6] = 0; a[7] = 255;
        }
        uint64_t bits = 0;
        for (int i = 0; i < 6; ++i) bits |= uint64_t(b[2 + i]) << (8 * i);
        for (int i = 0; i < 16; i++)
            px[i] = (px[i] & 0x00FFFFFF) | (a[(bits >> (3 * i)) & 7] << 24);
    }
}

static void decode_bc_swizzled(uint32_t *out, const uint8_t *src, uint32_t width, uint32_t height, int fmt) {
    const uint32_t bcx = width / 4, bcy = height / 4, bs = fmt == 1 ? 8 : 16;
    const uint32_t min = std::min(bcx, bcy);
    const uint32_t k = std::bit_width(min) - 1;
    auto spread = [](uint32_t v) {
        v &= 0xFFFF;
        v = (v | (v << 8)) & 0x00FF00FF; v = (v | (v << 4)) & 0x0F0F0F0F;
        v = (v | (v << 2)) & 0x33333333; v = (v | (v << 1)) & 0x55555555;
        return v;
    };
    std::vector<uint32_t> tx(bcx), ty(bcy);
    for (uint32_t x = 0; x < bcx; x++)
        tx[x] = (spread(x & (min - 1)) << 1) | (bcx > bcy ? (x >> k) << (2 * k) : 0);
    for (uint32_t y = 0; y < bcy; y++)
        ty[y] = spread(y & (min - 1)) | (bcy > bcx ? (y >> k) << (2 * k) : 0);
    uint32_t px[16];
    for (uint32_t by = 0; by < bcy; by++)
        for (uint32_t bx = 0; bx < bcx; bx++) {
            bc_block(src + size_t(tx[bx] | ty[by]) * bs, fmt, px);
            uint32_t *o = out + size_t(by) * 4 * width + bx * 4;
            for (int r = 0; r < 4; r++)
                std::memcpy(o + size_t(r) * width, px + 4 * r, 16);
        }
}

// ---- encoders ---------------------------------------------------------------
enum class Encoder { etc2comp, etcpak };

// rgba: R in the low byte. Returns the blocks in GL ETC2 byte order.
static std::vector<uint8_t> encode(Encoder enc, const std::vector<uint32_t> &rgba, uint32_t w, uint32_t h, bool alpha,
                                   unsigned jobs) {
    if (enc == Encoder::etcpak) {
        // etcpak reads BGRA-ordered texels (B in the low byte).
        std::vector<uint32_t> bgra(rgba.size());
        for (size_t i = 0; i < rgba.size(); ++i) {
            const uint32_t v = rgba[i];
            bgra[i] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFF) | ((v & 0xFF) << 16);
        }
        const uint32_t blocks = (w / 4) * (h / 4);
        std::vector<uint8_t> out(size_t(blocks) * (alpha ? 16 : 8));
        if (alpha)
            CompressEtc2Rgba(bgra.data(), reinterpret_cast<uint64_t *>(out.data()), blocks, w, true);
        else
            CompressEtc2Rgb(bgra.data(), reinterpret_cast<uint64_t *>(out.data()), blocks, w, true);
        return out;
    }
    std::vector<float> pixels(rgba.size() * 4);
    for (size_t i = 0; i < rgba.size(); ++i)
        for (int c = 0; c < 4; ++c)
            pixels[i * 4 + c] = ((rgba[i] >> (8 * c)) & 0xFF) / 255.0f;
    Etc::Image image(pixels.data(), w, h, Etc::RGBA);
    image.Encode(alpha ? Etc::Image::Format::RGBA8 : Etc::Image::Format::RGB8, Etc::RGBA, 10.0f, jobs, jobs);
    const std::unique_ptr<uint8_t[]> bits(image.GetEncodingBits());
    return std::vector<uint8_t>(bits.get(), bits.get() + image.GetEncodingBitsBytes());
}

// The first-exit encoder (osrt-etc2-build --consume) uses this too: etcpak,
// so a few run-time textures encode in about a second instead of minutes.
std::vector<uint8_t> etc2_encode_fast(const uint8_t *rgba, uint32_t w, uint32_t h, bool alpha) {
    std::vector<uint32_t> px(size_t(w) * h);
    std::memcpy(px.data(), rgba, px.size() * 4);
    return encode(Encoder::etcpak, px, w, h, alpha, 1);
}

// PSNR over RGB (and alpha when present), decoding with etcpak's decoder.
static double psnr(const std::vector<uint8_t> &blocks, const std::vector<uint32_t> &rgba, uint32_t w, uint32_t h, bool alpha) {
    std::vector<uint32_t> dec(size_t(w) * h);
    if (alpha) DecodeRGBA(reinterpret_cast<const uint64_t *>(blocks.data()), dec.data(), w, h);
    else DecodeRGB(reinterpret_cast<const uint64_t *>(blocks.data()), dec.data(), w, h);
    double se = 0; size_t n = 0;
    for (size_t i = 0; i < dec.size(); ++i) {
        const uint32_t a = rgba[i], b = dec[i];
        // Colour is compared premultiplied: under alpha 0 it never shows.
        const int aa = alpha ? int(a >> 24) : 255, ab = alpha ? int(b >> 24) : 255;
        for (int c = 0; c < (alpha ? 4 : 3); ++c) {
            const int va = int((a >> (8 * c)) & 0xFF), vb = int((b >> (8 * c)) & 0xFF);
            const int d = c == 3 ? va - vb : (va * aa - vb * ab) / 255;
            se += d * d; ++n;
        }
    }
    const double mse = se / std::max<size_t>(1, n);
    return mse ? 10 * std::log10(255.0 * 255.0 / mse) : 99;
}

// ---- archive walk ---------------------------------------------------------------
struct Texture { std::string cpk, file; uint64_t offset, packed; uint32_t gxt, data, w, h; int bc; uint64_t key; };

static bool read_at(std::ifstream &f, uint64_t off, size_t n, std::vector<uint8_t> &out) {
    out.resize(n);
    f.seekg(std::streamoff(off));
    return bool(f.read(reinterpret_cast<char *>(out.data()), std::streamsize(n)));
}

static bool cpk_files(const fs::path &cpk, std::vector<Texture> &list) {
    std::ifstream f(cpk, std::ios::binary);
    std::vector<uint8_t> h, t;
    if (!read_at(f, 0, 0x10, h) || std::memcmp(h.data(), "CPK ", 4) || !read_at(f, 0x10, le32(&h[8]), t))
        return false;
    std::vector<Row> rows; std::vector<Names> strs;
    if (!utf_table(t, rows, strs) || rows.empty()) return false;
    const uint64_t toc = rows[0]["TocOffset"], content = rows[0]["ContentOffset"];
    const uint64_t base = content ? std::min(toc, content) : toc;
    if (!read_at(f, toc, 0x10, h) || !read_at(f, toc + 0x10, le32(&h[8]), t)) return false;
    rows.clear(); strs.clear();
    if (!utf_table(t, rows, strs)) return false;
    for (size_t i = 0; i < rows.size(); ++i) {
        std::string name = strs[i]["FileName"];
        std::string low = name;
        std::transform(low.begin(), low.end(), low.begin(), ::tolower);
        if (low.size() < 4 || low.compare(low.size() - 4, 4, ".ftx")) continue;
        const std::string dir = strs[i]["DirName"];
        list.push_back({cpk.string(), dir.empty() ? name : dir + "/" + name, base + rows[i]["FileOffset"],
                        rows[i]["FileSize"], 0, 0, 0, 0, 0, 0});
    }
    return true;
}

static bool eligible(uint32_t w, uint32_t h, uint32_t async_min) {
    return w >= 8 && h >= 8 && std::has_single_bit(w) && std::has_single_bit(h) && uint64_t(w) * h <= etc2_max_pixels &&
           std::max(w, h) < async_min && std::max(w, h) < 2048;
}

// Lists the cache-eligible textures inside one FTX file.
static void ftx_textures(const Texture &file, const std::vector<uint8_t> &d, uint32_t async_min, std::vector<Texture> &out) {
    for (size_t i = 0; i + 0x20 <= d.size(); ++i) {
        if (std::memcmp(&d[i], "GXT\0", 4)) continue;
        const uint32_t count = le32(&d[i + 8]);
        for (uint32_t t = 0; t < count && i + 0x20 + 0x20 * (t + 1) <= d.size(); ++t) {
            const uint8_t *e = &d[i + 0x20 + 0x20 * t];
            const uint32_t off = le32(e), type = le32(e + 16), fmt = le32(e + 20);
            const uint32_t w = le16(e + 24), h = le16(e + 26), mips = le16(e + 28);
            const uint32_t base = fmt & 0x9f000000u;
            const int bc = base == 0x85000000u ? 1 : base == 0x86000000u ? 2 : base == 0x87000000u ? 3 : 0;
            if (!bc || type != 0 || mips > 1 || !eligible(w, h, async_min)) continue;
            const size_t size = size_t(w / 4) * (h / 4) * (bc == 1 ? 8 : 16);
            if (i + off + size > d.size()) continue;
            Texture tex = file;
            tex.gxt = uint32_t(i); tex.data = uint32_t(i + off); tex.w = w; tex.h = h; tex.bc = bc;
            tex.key = hash_memory(&d[i + off], size) ^ (uint64_t(bc) << 60);
            out.push_back(tex);
        }
        i += 3;
    }
}

static std::string cache_name(const Texture &t) {
    char name[96];
    std::snprintf(name, sizeof name, "%016llx_%ux%u_%ux%u_1_%08x", static_cast<unsigned long long>(t.key), t.w, t.h,
                  t.w, t.h, t.bc != 1 ? 1u : 0u);
    return name;
}

int prebuild_main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: osrt-etc2-build --from-game <gamedata-dir> <cache-dir> [--encoder etcpak|etc2comp] "
                             "[--jobs N] [--bench N] [--limit N]\n");
        return 2;
    }
    const fs::path game = argv[1], cache = argv[2];
    Encoder enc = Encoder::etcpak;
    unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
    int bench = 0; size_t limit = SIZE_MAX;
    std::string match;
    for (int i = 3; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--encoder") enc = v == "etc2comp" ? Encoder::etc2comp : Encoder::etcpak;
        else if (k == "--jobs") jobs = std::max(1, std::atoi(v.c_str()));
        else if (k == "--bench") bench = std::atoi(v.c_str());
        else if (k == "--match") match = v;
        else if (k == "--limit") limit = std::strtoul(v.c_str(), nullptr, 10);
    }
    const char *amin = std::getenv("DCRT_ASYNC_TEX_MIN");
    const char *async = std::getenv("DCRT_ASYNC_TEX");
    const uint32_t async_min = async && !std::strcmp(async, "0") ? 1u << 30 : amin ? std::strtoul(amin, nullptr, 10) : 1024u;

    std::vector<Texture> files;
    std::vector<fs::path> cpks;
    for (const auto &e : fs::directory_iterator(game)) {
        std::string ext = e.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (e.is_regular_file() && ext == ".cpk") cpks.push_back(e.path());
    }
    std::sort(cpks.begin(), cpks.end());
    for (const auto &c : cpks)
        if (!cpk_files(c, files))
            std::fprintf(stderr, "could not read %s\n", c.string().c_str());
    std::fprintf(stderr, "%zu texture files in %zu archives\n", files.size(), cpks.size());
    fs::create_directories(cache);

    std::atomic<size_t> next{0}, done_files{0}, written{0}, skipped{0}, failed{0};
    std::atomic<uint64_t> pixels{0};
    std::mutex lock;
    std::set<uint64_t> seen;
    std::vector<std::pair<double, double>> bench_ms, bench_db;
    const auto t0 = std::chrono::steady_clock::now();
    auto worker = [&] {
        std::ifstream f;
        std::string open_name;
        std::vector<uint8_t> packed, data;
        for (;;) {
            const size_t i = next++;
            if (i >= files.size()) return;
            const Texture &file = files[i];
            if (file.cpk != open_name) { f = std::ifstream(file.cpk, std::ios::binary); open_name = file.cpk; }
            std::vector<Texture> texs;
            if (read_at(f, file.offset, file.packed, packed) && crilayla(packed, data))
                ftx_textures(file, data, async_min, texs);
            else
                ++failed;
            for (const auto &t : texs) {
                if (!match.empty() && t.file.find(match) == std::string::npos) continue;
                {
                    std::lock_guard<std::mutex> l(lock);
                    if (!seen.insert(t.key).second) continue;
                    if (bench && int(bench_ms.size()) >= bench) return;
                }
                const fs::path out = cache / (cache_name(t) + ".etc2");
                std::error_code ec;
                if (!bench && fs::exists(out, ec)) { ++skipped; continue; }
                if (written + skipped >= limit) return;
                std::vector<uint32_t> rgba(size_t(t.w) * t.h);
                decode_bc_swizzled(rgba.data(), &data[t.data], t.w, t.h, t.bc);
                bool alpha = false;
                for (uint32_t v : rgba) if ((v >> 24) != 255) { alpha = true; break; }
                if (bench) {
                    const auto a = std::chrono::steady_clock::now();
                    const auto fast = encode(Encoder::etcpak, rgba, t.w, t.h, alpha, 1);
                    const auto b = std::chrono::steady_clock::now();
                    const auto slow = encode(Encoder::etc2comp, rgba, t.w, t.h, alpha, 1);
                    const auto c = std::chrono::steady_clock::now();
                    const double mf = std::chrono::duration<double, std::milli>(b - a).count();
                    const double ms = std::chrono::duration<double, std::milli>(c - b).count();
                    const double pf = psnr(fast, rgba, t.w, t.h, alpha), ps = psnr(slow, rgba, t.w, t.h, alpha);
                    if (const char *dir = std::getenv("OSRT_BENCH_DUMP")) {
                        auto put = [&](const char *tag, const std::vector<uint32_t> &px) {
                            char nm[160];
                            std::snprintf(nm, sizeof nm, "%s/%016llx_%ux%u_%s.rgba", dir,
                                          static_cast<unsigned long long>(t.key), t.w, t.h, tag);
                            std::ofstream(nm, std::ios::binary).write(reinterpret_cast<const char *>(px.data()),
                                                                      std::streamsize(px.size() * 4));
                        };
                        std::vector<uint32_t> df(rgba.size()), ds(rgba.size());
                        auto *fb = reinterpret_cast<const uint64_t *>(fast.data());
                        auto *sb = reinterpret_cast<const uint64_t *>(slow.data());
                        if (alpha) { DecodeRGBA(fb, df.data(), t.w, t.h); DecodeRGBA(sb, ds.data(), t.w, t.h); }
                        else { DecodeRGB(fb, df.data(), t.w, t.h); DecodeRGB(sb, ds.data(), t.w, t.h); }
                        put("src", rgba); put("etcpak", df); put("etc2comp", ds);
                    }
                    std::lock_guard<std::mutex> l(lock);
                    std::printf("%s %ux%u %s etcpak %.1f ms %.2f dB | etc2comp %.1f ms %.2f dB\n", t.file.c_str(), t.w,
                                t.h, alpha ? "rgba" : "rgb", mf, pf, ms, ps);
                    bench_ms.push_back({mf, ms}); bench_db.push_back({pf, ps});
                    pixels += uint64_t(t.w) * t.h;
                    continue;
                }
                const auto blocks = encode(enc, rgba, t.w, t.h, alpha, 1);
                const uint32_t bytes = uint32_t(blocks.size());
                if (bytes != (t.w / 4) * (t.h / 4) * (alpha ? 16u : 8u)) { ++failed; continue; }
                const Etc2Header header = {{'D','C','R','T','E','T','C','2'}, 1, t.w, t.h, t.w, t.h, 1,
                    alpha ? etc2_rgba8 : etc2_rgb8, bytes, t.key, etc2_checksum(blocks.data(), bytes)};
                if (etc2_write_file(out.string(), &header, sizeof header, blocks.data(), bytes)) {
                    ++written; pixels += uint64_t(t.w) * t.h;
                } else {
                    ++failed;
                }
            }
            const size_t n = ++done_files;
            if (!bench && (n % 50 == 0 || n == files.size())) {
                std::lock_guard<std::mutex> l(lock);
                std::printf("progress %zu/%zu files, %zu textures written\n", n, files.size(), size_t(written));
                std::fflush(stdout);
            }
        }
    };
    std::vector<std::thread> threads;
    for (unsigned j = 0; j < jobs; ++j) threads.emplace_back(worker);
    for (auto &t : threads) t.join();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (bench) {
        double a = 0, b = 0, c = 0, d = 0;
        for (size_t i = 0; i < bench_ms.size(); ++i) {
            a += bench_ms[i].first; b += bench_ms[i].second; c += bench_db[i].first; d += bench_db[i].second;
        }
        const double n = std::max<size_t>(1, bench_ms.size());
        std::printf("bench %zu textures, %.1f Mpx: etcpak %.0f ms total, avg %.2f dB | etc2comp %.0f ms total, avg %.2f dB\n",
                    bench_ms.size(), pixels / 1e6, a, c / n, b, d / n);
        return 0;
    }
    std::printf("%zu ETC2 entries written, %zu already there, %zu failed, %.1f Mpx in %.0f s\n", size_t(written),
                size_t(skipped), size_t(failed), pixels / 1e6, s);
    return failed ? 1 : 0;
}
