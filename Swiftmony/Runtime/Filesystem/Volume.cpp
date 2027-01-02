// SPDX-License-Identifier: AGPL-3.0-only
// EROFS, LZ4 and ext4 readers adapted from NarYuki/Droidmony, native/image.cc
// (7462d243). Swiftmony reads individual files without mounting or extracting links.
#include "../Bridge.h"
#include "Volume.hpp"
#include <algorithm>
#include <deque>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
struct Image;
constexpr u64 maxFileSize = 128u << 20;
struct Node {
    u64 size;
    u32 mode;
    u32 links;
    u64 a, b; /* where its data is: by kind of file system */
    u8 layout;
};
struct Image {
    int fd;
    u64 n;
    bool ext;
    u32 bs;
    u64 meta;
    u32 per, isz, dsz, first;
    bool wide;
    u8 *win[2];
    u64 win_at[2];
    u32 win_len[2];
    int next; /* the pieces of it held now, see ip() */
};
struct Job {
    Image im;
    char err[200];
};
#define BAD(...)                                                                                             \
    do {                                                                                                     \
        if (!j.err[0])                                                                                       \
            snprintf(j.err, sizeof j.err, __VA_ARGS__);                                                      \
        return false;                                                                                        \
    } while (0)
// An image lies in the container as a file, and some are many gigabytes: held whole (mapped), its pages
// counted against the app, and on a phone that has just enough memory Android ended it while it unpacked one.
// Only two small windows are read at a time, with pread; a walk of the tree alternates between its tables and
// its files, so there are two.
static const u32 WINSZ = 1u << 16;
/** `len` bytes of the image at `at`, in one of the windows; null when they cannot be read. */
static const u8 *ip(Image &i, u64 at, u32 len) {
    if (at > i.n || i.n - at < len || len > WINSZ) {
        errno = EIO;
        return nullptr;
    }
    for (int s = 0; s < 2; s++)
        if (i.win[s] && at >= i.win_at[s] && at + len <= i.win_at[s] + (u64)i.win_len[s])
            return i.win[s] + (at - i.win_at[s]);
    int s = i.next;
    i.next ^= 1;
    if (!i.win[s] && !(i.win[s] = (u8 *)malloc(WINSZ)))
        return nullptr;
    u64 base = at & ~(u64)(WINSZ - 1);
    if (at - base + len > WINSZ)
        base = at;
    u32 want = (u32)(i.n - base < WINSZ ? i.n - base : WINSZ), got = 0;
    while (got < want) {
        ssize_t k = pread(i.fd, i.win[s] + got, want - got, (off_t)(base + got));
        if (k < 0) {
            if (errno == EINTR)
                continue;
            got = 0;
            break;
        }
        if (!k) {
            errno = EIO;
            break;
        }
        got += (u32)k;
    }
    i.win_at[s] = got ? base : 0;
    i.win_len[s] = got;
    if (at + len > i.win_at[s] + (u64)got) {
        if (!errno)
            errno = EIO;
        return nullptr;
    }
    return i.win[s] + (at - base);
}
template <class T> static bool get(Image &i, u64 at, T &v) {
    if (at > i.n || i.n - at < sizeof v)
        return false;
    const u8 *p = ip(i, at, sizeof v);
    if (!p)
        return false;
    memcpy(&v, p, sizeof v);
    return true;
}

// ---- lz4: one block, exactly n bytes come out ----
static bool lz4(const u8 *s, const u8 *se, u8 *o, u32 n) {
    u8 *w = o, *we = o + n;
    while (s < se) {
        u8 t = *s++;
        u32 l = t >> 4;
        if (l == 15) {
            u8 c;
            do {
                if (s >= se)
                    return false;
                c = *s++;
                l += c;
                if (l > 1u << 28)
                    return false;
            } while (c == 255);
        }
        if (l > (u32)(se - s))
            return false;
        if (l >= (u32)(we - w)) {
            memcpy(w, s, we - w);
            return true;
        }
        memcpy(w, s, l);
        w += l;
        s += l;
        if (se - s < 2)
            return false;
        u32 f = s[0] | s[1] << 8;
        s += 2;
        if (!f || f > (u32)(w - o))
            return false;
        u32 m = t & 15;
        if (m == 15) {
            u8 c;
            do {
                if (s >= se)
                    return false;
                c = *s++;
                m += c;
                if (m > 1u << 28)
                    return false;
            } while (c == 255);
        }
        m += 4;
        if (m > (u32)(we - w))
            m = (u32)(we - w);
        const u8 *r = w - f;
        if (f >= 16 && (u32)(we - w) >= m + 16) {
            u8 *e = w + m;
            do {
                memcpy(w, r, 16);
                w += 16;
                r += 16;
            } while (w < e);
            w = e;
        } else
            while (m--)
                *w++ = *r++;
        if (w == we)
            return true;
    }
    return w == we;
}

// ---- EROFS ----
static bool e_node(Image &i, u64 nid, Node &o) {
    u64 at = i.meta + nid * 32;
    if (nid > i.n / 32)
        return false;
    u16 f, x, m;
    if (!get(i, at, f) || !get(i, at + 2, x) || !get(i, at + 4, m))
        return false;
    o.mode = m;
    o.layout = f >> 1 & 7;
    u32 raw, v;
    u64 hd = f & 1 ? 64 : 32;
    if (f & 1) {
        if (!get(i, at + 8, o.size) || !get(i, at + 16, raw) || !get(i, at + 44, v))
            return false;
        o.links = v;
    } else {
        u16 l;
        if (!get(i, at + 8, v) || !get(i, at + 6, l) || !get(i, at + 16, raw))
            return false;
        o.size = v;
        o.links = l;
    }
    o.a = raw;
    o.b = at + hd + (x ? 12 + 4 * (u64)(x - 1) : 0);
    return true;
}
struct Out {
    u8 *buf;
    u64 cap, len, offset = 0;
};
static bool put(Out &o, const u8 *p, u64 n) {
    if (n > o.cap - o.len)
        return false;
    memcpy(o.buf + o.len, p, n);
    o.len += n;
    return true;
}
/** `len` bytes of the image at `at` to the output, in pieces no larger than a window. */
static bool put_image(Out &o, Image &i, u64 at, u64 len) {
    if (at > i.n || i.n - at < len) {
        errno = EIO;
        return false;
    }
    while (len) {
        u64 rest = (u64)WINSZ - (at & (WINSZ - 1));
        u32 n = (u32)(len < rest ? len : rest);
        const u8 *p = ip(i, at, n);
        if (!p)
            return false;
        if (!put(o, p, n))
            return false;
        at += n;
        len -= n;
    }
    return true;
}
static bool e_packed(Job &j, const Node &n, Out &o) {
    Image &i = j.im;
    u64 h = (n.b + 7) & ~7ull;
    u16 adv = 0;
    u8 alg = 0, cl = 0;
    if (!get(i, h + 4, adv) || !get(i, h + 6, alg) || !get(i, h + 7, cl) || alg || cl & 7 || adv & ~1u)
        BAD("a kind of compression that is not known here (%x %x %x)", adv, alg, cl);
    u64 total = (n.size + 4095) >> 12;
    bool full = n.layout == 1;
    u64 base = full ? h + 16 : h + 8;
    u64 c4 = 0, c2 = 0;
    if (!full) {
        c4 = (32 - base % 32) / 4;
        if (c4 == 8)
            c4 = 0;
        if (c4 > total)
            c4 = total;
        if (adv & 1)
            c2 = (total - c4) & ~15ull;
    }
    static thread_local u8 out[1 << 20];
    bool have = false, plain = false;
    u64 start = 0;
    u32 blk = 0;
    auto flush = [&](u64 end) -> bool {
        if (!have)
            return true;
        if (end > n.size)
            end = n.size;
        u64 first = std::max(start, o.offset), last = std::min(end, o.offset + o.cap);
        if (last <= first)
            return true;
        auto emit = [&](const u8 *bytes) { return put(o, bytes + (first - start), last - first); };
        u64 len = end - start;
        if (len > sizeof out)
            BAD("a piece of %llu bytes", (unsigned long long)len);
        u64 at = (u64)blk << 12;
        if (at > i.n || i.n - at < 4096)
            BAD("a block outside of the image");
        const u8 *s = ip(i, at, 4096), *se = s ? s + 4096 : nullptr;
        if (!s)
            BAD("a block outside of the image");
        if (plain) {
            if (len > 4096)
                BAD("a plain piece of %llu bytes", (unsigned long long)len);
            return emit(s);
        }
        while (s < se && !*s) {
            s++;
        }
        if (!lz4(s, se, out, (u32)len))
            BAD("a damaged piece");
        return emit(out);
    };
    // Seek back from the requested page to the extent containing the
    // first byte, then walk forward. Bound the search by the LZ4 buffer.
    u64 earliest = o.offset > sizeof out ? (o.offset - sizeof out) >> 12 : 0;
    u64 k = o.offset >> 12;
    while (k < total) {
        u32 type, ofs, b = 0;
        if (full) {
            u64 p = base + k * 8;
            u16 a, c;
            if (!get(i, p, a) || !get(i, p + 2, c) || !get(i, p + 4, b))
                BAD("cut off");
            type = a & 3;
            ofs = c;
        } else {
            u64 p = base, l = k;
            u32 sh = 2;
            if (l >= c4) {
                p += c4 * 4;
                l -= c4;
                if (l < c2)
                    sh = 1;
                else {
                    p += c2 * 2;
                    l -= c2;
                }
            }
            p += l << sh;
            u32 cnt = sh == 2 ? 2 : 16, bits = sh == 2 ? 16 : 14;
            u64 pack = p & ~(u64)((cnt << sh) - 1);
            int at = (int)((p - pack) >> sh);
            if (pack > i.n || i.n - pack < (cnt << sh))
                BAD("cut off");
            const u8 *idx = ip(i, pack, cnt << sh);
            if (!idx)
                BAD("cut off");
            auto one = [&](int q, u32 &t) {
                u32 pos = bits * q, v = 0;
                u32 left = (cnt << sh) - pos / 8;
                memcpy(&v, idx + pos / 8, left < 4 ? left : 4);
                v >>= pos & 7;
                t = v >> 12 & 3;
                return v & 4095;
            };
            ofs = one(at, type);
            if (type != 2) {
                memcpy(&b, idx + (cnt << sh) - 4, 4);
                u32 nb = 1;
                int q = at;
                while (q > 0) {
                    --q;
                    u32 t, lo = one(q, t);
                    if (t == 2)
                        q -= lo;
                    if (q >= 0)
                        ++nb;
                }
                b += nb;
            }
        }
        if (type == 3 || (type != 2 && ofs >= 4096))
            BAD("a kind of piece that is not known here");
        u64 at = (k << 12) + ofs;
        if (!have && (type == 2 || at > o.offset)) {
            if (k == earliest)
                BAD("the start is missing");
            --k;
            continue;
        }
        if (!k && at)
            BAD("the start is missing");
        ++k;
        if (type == 2)
            continue;
        if (!flush(at))
            return false;
        if (o.len == o.cap)
            return true;
        have = true;
        start = at;
        blk = b;
        plain = type == 0;
    }
    if (n.size && !have)
        BAD("no pieces");
    return flush(n.size);
}
static bool e_data(Job &j, const Node &n, Out &o) {
    Image &i = j.im;
    if (n.layout == 1 || n.layout == 3)
        return e_packed(j, n, o);
    if (n.layout != 0 && n.layout != 2)
        BAD("a layout that is not known here (%d)", n.layout);
    u64 tail = n.layout == 2 ? n.size & 4095 : 0, main = n.size - tail, at = n.a << 12;
    if ((main && (at > i.n || i.n - at < main)) || (tail && (n.b > i.n || i.n - n.b < tail)))
        BAD("data outside of the image");
    if (o.offset < main && !put_image(o, i, at + o.offset, std::min(main - o.offset, o.cap)))
        return false;
    return o.len == o.cap || put_image(o, i, n.b + (o.offset + o.len - main), o.cap - o.len);
}

// ---- ext4 ----
static bool x_node(Image &i, u64 no, Node &o) {
    if (!no)
        return false;
    u64 g = (no - 1) / i.per, k = (no - 1) % i.per;
    u32 lo, hi = 0;
    u64 d = (u64)(i.first + 1) * i.bs + g * i.dsz;
    if (!get(i, d + 8, lo) || (i.wide && !get(i, d + 40, hi)))
        return false;
    u64 at = ((u64)hi << 32 | lo) * i.bs + k * i.isz;
    u16 m, l;
    u32 s, sh, fl;
    if (!get(i, at, m) || !get(i, at + 26, l) || !get(i, at + 4, s) || !get(i, at + 108, sh) ||
        !get(i, at + 32, fl) || at + 100 > i.n)
        return false;
    o.mode = m;
    o.links = l;
    o.size = (m & 0170000) == 0100000 || (m & 0170000) == 040000 ? (u64)sh << 32 | s : s;
    o.a = at + 40;
    o.b = fl;
    o.layout = 0;
    return true;
}
static bool x_tree(Job &j, u64 at, u64 room, u64 size, u64 &pos, Out &o, int depth) {
    Image &i = j.im;
    u16 mg, n, mx, dp;
    if (!get(i, at, mg) || !get(i, at + 2, n) || !get(i, at + 4, mx) || !get(i, at + 6, dp) || mg != 0xf30a ||
        n > mx || 12 + 12 * (u64)n > room || depth > 5 || dp > 5)
        BAD("a damaged list of extents");
    static const u8 zero[65536] = {};
    for (u32 k = 0; k < n; k++) {
        u64 e = at + 12 + 12 * k;
        u32 l;
        if (!get(i, e, l))
            BAD("cut off");
        if (dp) {
            u32 lo;
            u16 hi;
            if (!get(i, e + 4, lo) || !get(i, e + 8, hi))
                BAD("cut off");
            if (!x_tree(j, ((u64)hi << 32 | lo) * i.bs, i.bs, size, pos, o, depth + 1))
                return false;
            continue;
        }
        u16 len, hi;
        u32 lo;
        if (!get(i, e + 4, len) || !get(i, e + 6, hi) || !get(i, e + 8, lo))
            BAD("cut off");
        bool none = len > 32768;
        if (none)
            len -= 32768;
        u64 from = (u64)l * i.bs, b = ((u64)hi << 32 | lo) * i.bs, c = (u64)len * i.bs;
        if (from < pos)
            BAD("extents out of order");
        if (from >= size)
            return true;
        if (from + c > size)
            c = size - from;
        if (!none && (b > i.n || i.n - b < c))
            BAD("data outside of the image");
        auto gap = [&](u64 to) {
            while (pos < to) {
                u64 q = to - pos > sizeof zero ? sizeof zero : to - pos;
                if (!put(o, zero, q))
                    return false;
                pos += q;
            }
            return true;
        };
        if (!gap(from) || (none ? !gap(from + c) : !put_image(o, i, b, c)))
            BAD("%s", strerror(errno));
        pos = from + c;
    }
    if (!depth && pos < size) {
        while (pos < size) {
            u64 q = size - pos > sizeof zero ? sizeof zero : size - pos;
            if (!put(o, zero, q))
                BAD("%s", strerror(errno));
            pos += q;
        }
    }
    return true;
}
static bool x_data(Job &j, const Node &n, Out &o) {
    if ((n.mode & 0170000) == 0120000 && n.size < 60)
        return put_image(o, j.im, n.a, n.size);
    if (n.b & 0x10000000) {
        if (n.size > 60)
            BAD("a file inside its own description");
        return put_image(o, j.im, n.a, n.size);
    }
    if (!(n.b & 0x80000))
        BAD("a file without extents");
    u64 pos = 0;
    return x_tree(j, n.a, 60, n.size, pos, o, 0);
}

static bool node(Image &i, u64 n, Node &o) { return i.ext ? x_node(i, n, o) : e_node(i, n, o); }
static bool data(Job &j, const Node &n, Out &o) { return j.im.ext ? x_data(j, n, o) : e_data(j, n, o); }

struct Volume::Partition {
    Job j{};
    u64 root = 0;
    ~Partition() {
        free(j.im.win[0]);
        free(j.im.win[1]);
        close(j.im.fd);
    }

    void load(int fd) {
        auto &i = j.im;
        i.fd = fd;
        struct stat st;
        if (fstat(fd, &st) || st.st_size < 4096)
            throw std::runtime_error("分区镜像过短");
        i.n = st.st_size;
        auto h = ip(i, 1024, 512);
        if (!h)
            throw std::runtime_error("分区读取失败");
        u32 m;
        u16 x;
        memcpy(&m, h, 4);
        memcpy(&x, h + 56, 2);
        bool ok = false;
        if (m == 0xe0f5e1e2) {
            u16 r;
            u32 mb, inc;
            memcpy(&r, h + 14, 2);
            memcpy(&mb, h + 40, 4);
            memcpy(&inc, h + 80, 4);
            if (h[12] != 12 || inc & ~1u)
                snprintf(j.err, sizeof j.err, "a newer kind of EROFS (%x)", inc);
            else {
                i.bs = 4096;
                i.meta = (u64)mb << 12;
                root = r;
                ok = true;
            }
        } else if (x == 0xef53) {
            u32 lg, inc;
            memcpy(&lg, h + 24, 4);
            memcpy(&i.per, h + 40, 4);
            memcpy(&i.first, h + 20, 4);
            u16 is, ds;
            memcpy(&is, h + 88, 2);
            memcpy(&ds, h + 254, 2);
            memcpy(&inc, h + 96, 4);
            i.ext = true;
            i.bs = lg < 7 ? 1024u << lg : 0;
            i.isz = is;
            i.wide = inc & 0x80;
            i.dsz = i.wide ? ds : 32;
            root = 2;
            if (!i.bs || !i.per || is < 128 || i.dsz < 32 ||
                inc & ~(u32)(0x2 | 0x40 | 0x80 | 0x200 | 0x8000 | 0x2000))
                snprintf(j.err, sizeof j.err, "a newer kind of ext4 (%x)", inc);
            else
                ok = true;
        } else
            snprintf(j.err, sizeof j.err, "not a file system that is known here");

        if (!ok)
            throw std::runtime_error(j.err);
    }

    // Directory walks alternate between inode metadata and file data, which
    // otherwise evict each other from the two image windows on every lookup.
    std::unordered_map<u64, Node> inodes;
    Node describe(u64 id) {
        if (auto it = inodes.find(id); it != inodes.end())
            return it->second;
        Node n{};
        if (!node(j.im, id, n))
            throw std::runtime_error("读取 inode 失败");
        if (inodes.size() == 4096)
            inodes.clear();
        inodes.emplace(id, n);
        return n;
    }

    File::Bytes bytes(const Node &n, u64 offset = 0, u64 count = UINT64_MAX) {
        if (n.size > (S_ISDIR(n.mode) ? 16u << 20 : maxFileSize))
            throw std::system_error(EFBIG, std::generic_category());
        if (offset >= n.size || !count)
            return {};
        File::Bytes buf(std::min(n.size - offset, count));
        Out out{buf.data(), buf.size(), 0, offset};
        j.err[0] = 0;
        if (!data(j, n, out) || out.len != out.cap)
            throw std::runtime_error(j.err[0] ? j.err : "文件数据不完整");
        return buf;
    }

    using Entries = std::map<std::string, u64>;
    std::map<u64, Entries> cache;
    const Entries &contents(u64 id) {
        if (auto it = cache.find(id); it != cache.end())
            return it->second;
        Node dir = describe(id);
        if (!S_ISDIR(dir.mode))
            throw std::system_error(ENOTDIR, std::generic_category());
        auto buf = bytes(dir);
        Entries entries;
        auto insert = [&](const u8 *name, size_t len, u64 ino) {
            std::string s((const char *)name, len);
            if (!s.empty() && s != "." && s != ".." && s.find('/') == std::string::npos &&
                s.find('\0') == std::string::npos)
                entries.emplace(std::move(s), ino);
        };
        for (size_t at = 0; at < buf.size(); at += j.im.bs) {
            const u8 *p = buf.data() + at;
            size_t room = std::min<size_t>(j.im.bs, buf.size() - at);
            auto word = [&](size_t off) { return p[off] | (unsigned)p[off + 1] << 8; };
            if (j.im.ext) {
                for (size_t q = 0; q + 8 <= room;) {
                    u32 ino;
                    memcpy(&ino, p + q, 4);
                    auto len = word(q + 4);
                    u8 nl = p[q + 6];
                    if (len < 8u + nl || len > room - q)
                        throw std::runtime_error("ext4 目录损坏");
                    if (ino)
                        insert(p + q + 8, nl, ino);
                    q += len;
                }
            } else {
                if (room < 12 || !word(8) || word(8) > room || word(8) % 12)
                    throw std::runtime_error("EROFS 目录损坏");
                const auto end = word(8);
                for (unsigned q = 0; q < end; q += 12) {
                    u64 ino;
                    memcpy(&ino, p + q, 8);
                    auto a = word(q + 8), b = q + 12 < end ? word(q + 20) : (unsigned)room;
                    if (a < end || a >= b || b > room)
                        throw std::runtime_error("EROFS 文件名损坏");
                    insert(p + a, strnlen((const char *)p + a, b - a), ino);
                }
            }
        }
        if (cache.size() >= 128)
            cache.clear();
        return cache.emplace(id, std::move(entries)).first->second;
    }
};

Volume::Volume(const std::string &directory) {
    for (auto name : {"system", "chip_prod", "sys_prod", "vendor", "cust"}) {
        int fd = open((directory + "/" + name + ".img").c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (errno == ENOENT && std::string(name) != "system")
                continue;
            throw std::system_error(errno, std::generic_category(), name);
        }
        auto part = std::make_shared<Partition>();
        part->load(fd);
        if (std::string(name) == "system") {
            const auto &top = part->contents(part->root);
            if (auto it = top.find(name); it != top.end())
                part->root = it->second;
        }
        partitions.emplace(name, part);
    }
}

static const std::map<std::string, std::string> aliases = {
    {"bin", "system/bin"}, {"lib", "system/lib"},       {"etc", "system/etc"},
    {"usr", "system/usr"}, {"init", "system/bin/init"}, {"chipset", "vendor"}};

static std::deque<std::string> components(const std::string &path) {
    std::deque<std::string> result;
    for (size_t start = 0; start < path.size();) {
        auto end = path.find('/', start);
        if (end == path.npos)
            end = path.size();
        if (end != start && !(end == start + 1 && path[start] == '.'))
            result.emplace_back(path, start, end - start);
        start = end + 1;
    }
    return result;
}

// Symlinks are interpreted inside the volume only. A guest path is never handed to Darwin.
std::optional<File> Volume::find(const std::string &path, bool follow) {
    auto todo = components(path);
    struct Level {
        std::string path;
        std::shared_ptr<Partition> part;
        u64 id;
    };
    std::vector<Level> stack;
    unsigned links = 0;
    while (!todo.empty()) {
        auto name = std::move(todo.front());
        todo.pop_front();
        if (name == "..") {
            if (!stack.empty())
                stack.pop_back();
            continue;
        }
        Level current;
        current.path = (stack.empty() ? std::string() : stack.back().path) + "/" + name;
        std::string target;
        if (stack.empty() && aliases.count(name)) {
            target = aliases.at(name);
            if (!follow && todo.empty())
                return File{current.path, S_IFLNK | 0777, target.size(),
                            [target] { return File::Bytes(target.begin(), target.end()); }};
        } else {
            if (stack.empty()) {
                auto part = partitions.find(name);
                if (part == partitions.end())
                    return std::nullopt;
                current.part = part->second;
                current.id = current.part->root;
            } else {
                current.part = stack.back().part;
                const auto &index = current.part->contents(stack.back().id);
                auto it = index.find(name);
                if (it == index.end())
                    return std::nullopt;
                current.id = it->second;
            }
            Node n = current.part->describe(current.id);
            if (S_ISLNK(n.mode) && (follow || !todo.empty())) {
                if (n.size > 4096)
                    throw std::system_error(ENAMETOOLONG, std::generic_category());
                auto b = current.part->bytes(n);
                target.assign(b.begin(), b.end());
            } else if (todo.empty()) {
                File file{current.path, n.mode, n.size, [part = current.part, n] { return part->bytes(n); }};
                if (!current.part->j.im.ext && S_ISREG(n.mode) && n.size >= 128 * 1024 &&
                    n.size <= maxFileSize)
                    file.readRange = [part = current.part, n](u64 offset, u64 count) {
                        return part->bytes(n, offset, count);
                    };
                return file;
            } else {
                if (!S_ISDIR(n.mode))
                    throw std::system_error(ENOTDIR, std::generic_category());
                stack.push_back(std::move(current));
                continue;
            }
        }
        if (++links > 40 || target.empty())
            throw std::system_error(ELOOP, std::generic_category());
        if (target[0] == '/')
            stack.clear();
        auto words = components(target);
        todo.insert(todo.begin(), words.begin(), words.end());
    }
    if (!stack.empty())
        return find(stack.back().path);
    return File{"/", S_IFDIR | 0755, 0, {}};
}
File Volume::lookup(const std::string &path, bool follow) {
    if (auto file = find(path, follow))
        return std::move(*file);
    throw std::system_error(ENOENT, std::generic_category(), path);
}

std::vector<File> Volume::list(const std::string &path) {
    auto dir = lookup(path);
    std::vector<File> files;
    if (dir.path == "/") {
        for (auto &[name, part] : partitions)
            files.push_back(lookup("/" + name));
        for (auto &[name, dest] : aliases)
            files.push_back(lookup("/" + name, false));
    } else {
        auto names = components(dir.path);
        auto part = partitions.at(names.front());
        auto id = part->root;
        names.pop_front();
        for (const auto &name : names)
            id = part->contents(id).at(name);
        for (auto &[name, ino] : part->contents(id)) {
            Node n = part->describe(ino);
            files.push_back({dir.path + "/" + name, n.mode, n.size, {}});
        }
    }
    return files;
}

char *sm_list(const char *directory, const char *path, SMEntry visit) {
    try {
        Volume volume(directory);
        for (auto &file : volume.list(path)) {
            if (S_ISLNK(file.mode)) {
                try {
                    auto target = volume.lookup(file.path);
                    file.mode = target.mode;
                    file.size = target.size;
                } catch (const std::system_error &) { /* dangling link */
                }
            }
            visit(file.path.c_str(), file.mode, file.size);
        }
        return nullptr;
    } catch (const std::exception &e) {
        return strdup(e.what());
    }
}
