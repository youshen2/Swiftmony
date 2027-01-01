#include "Guest.hpp"
#include "Filesystem/SystemData.hpp"
#include <unistd.h>

static void firmwareReads(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto file = p.volume.lookup("/system/lib64/libc.so");
    auto full = file.read();
    auto fd = Guest::call(p, 56, -100, g.text(file.path.c_str()));
    assert(fd >= 0 && full.size() > pageSize);
    constexpr auto out = Guest::buffer + 128;
    for (auto offset : {pageSize - 9, file.size / 2, file.size - 17, file.size}) {
        auto count = std::min<u64>(file.size - offset, 2048);
        assert(Guest::call(p, 67, fd, out, 2048, offset) == (s64)count);
        assert(!memcmp(p.pointer(out, Read), full.data() + offset, count));
    }
    assert(Guest::call(p, 63, fd, out, 4) == 4 && p.get<u32>(out) == 0x464c457f);

    // Fault in the end first, then read across a chunk boundary after closing the fd.
    auto shared = Guest::call(p, 222, 0, file.size, Read, 1, fd, 0);
    auto copy = Guest::call(p, 222, 0, file.size, Read | Write, 2, fd, 0);
    assert(shared > 0 && copy > 0 && Guest::call(p, 57, fd) == 0);
    assert(p.get<u8>(shared + file.size - 1) == full.back());
    auto offset = std::min<u64>(64 * 1024, file.size - 4) - 4;
    u64 word;
    memcpy(&word, full.data() + offset, sizeof word);
    assert(p.get<u64>(copy + offset) == word);
    auto changed = ~word;
    p.put(copy + offset, &changed, sizeof changed);
    assert(p.get<u64>(shared + offset) == word && p.get<u64>(copy + offset) == changed);
}

static void hardLinks(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto a = g.text("/data/a"), b = g.text("/data/b", 64), c = g.text("/data/c", 128);
    auto name = g.text("user.test", 192), data = g.text("hello", 256);
    constexpr u64 stat = Guest::buffer + 512;
    auto fd = Guest::call(p, 56, -100, a, 66, 0600);
    assert(fd >= 0 && Guest::call(p, 64, fd, data, 5) == 5);
    assert(Guest::call(p, 7, fd, name, data, 5) == 0);
    assert(Guest::call(p, 37, -100, a, -100, b) == 0);
    assert(Guest::call(p, 37, -100, b, -100, g.text("/tmp/b", 320)) == -18);
    assert(Guest::call(p, 80, fd, stat) == 0 && p.get<u32>(stat + 20) == 2);
    auto ino = p.get<u64>(stat + 8);
    assert(Guest::call(p, 291, -100, b, 0, 0x7ff, stat) == 0);
    assert(p.get<u64>(stat + 32) == ino && p.get<u32>(stat + 16) == 2);
    assert(Guest::call(p, 38, -100, a, -100, c) == 0);
    assert(Guest::call(p, 52, fd, 0644) == 0);
    assert(Guest::call(p, 79, -100, b, stat) == 0 && p.get<u32>(stat + 16) == (S_IFREG | 0644));

    char folder[] = "build/tests/archive-XXXXXX";
    assert(mkdtemp(folder));
    uint8_t key[32];
    arc4random_buf(key, sizeof key);
    SystemData archive{std::string(folder) + "/data.aea", key};
    archive.save(p);
    Guest restored(firmware);
    archive.restore(restored.p);
    auto &fs = *restored.p.scratch;
    auto node = fs.inode("/data/b");
    assert(node && node == fs.inode("/data/c") && node->links == 2);
    assert(node->data->length == 5 && node->attributes.at("user.test") == node->data->read());
    assert(unlink(archive.path.c_str()) == 0 && rmdir(folder) == 0);

    assert(Guest::call(p, 35, -100, c) == 0 && Guest::call(p, 35, -100, b) == 0);
    auto replacement = Guest::call(p, 56, -100, a, 66, 0600);
    assert(replacement >= 0 && Guest::call(p, 80, replacement, stat) == 0 && p.get<u64>(stat + 8) != ino);
    assert(Guest::call(p, 80, fd, stat) == 0 && p.get<u32>(stat + 20) == 0);
    assert(Guest::call(p, 10, fd, name, stat, 5) == 5 && memcmp(p.pointer(stat, Read), "hello", 5) == 0);
}

static void storageQuota(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto a = g.text("/data/file"), b = g.text("/data/link", 64), dev = g.text("/dev/block/by-name/userdata", 128);
    auto fd = Guest::call(p, 56, -100, a, 66, 0600);
    assert(fd >= 0 && Guest::call(p, 46, fd, 4097) == 0);
    assert(Guest::call(p, 55, fd, 501, 502) == 0);
    assert(Guest::call(p, 37, -100, a, -100, b) == 0);
    constexpr u64 out = Guest::buffer + 256;
    auto mounts = Guest::call(p, 56, -100, g.text("/proc/mounts", 192));
    auto count = Guest::call(p, 63, mounts, out, 1024);
    assert(count > 0);
    std::string_view table((const char *)p.pointer(out, Read), count);
    assert(table.find("/dev/block/by-name/userdata /data ") != table.npos);
    assert(Guest::call(p, 79, -100, dev, out) == 0 && S_ISBLK(p.get<u32>(out + 16)));
    assert(Guest::call(p, 44, fd, out) == 0 && p.get<u64>(out + 16) - p.get<u64>(out + 32) == 2);
    assert(Guest::call(p, 60, 0x80000700, dev, 501, out) == 0);
    assert(p.get<u64>(out + 16) == 8192 && p.get<u64>(out + 40) == 1);
    assert(Guest::call(p, 60, 0x80000701, dev, 502, out) == 0 && p.get<u32>(out + 64) == 10);
    auto first = Guest::call(p, 56, -100, g.text("/data/another", 192), 66, 0600);
    assert(Guest::call(p, 55, first, 777, 777) == 0);
    assert(Guest::call(p, 60, 0x80000900, dev, 500, out) == 0 && p.get<u32>(out + 68) == 501);
    assert(p.get<u64>(out + 16) == 8192 && p.get<u64>(out + 40) == 1);
    assert(Guest::call(p, 60, 0x80000900, dev, 777, out) == 0 && p.get<u32>(out + 68) == 777);
    assert(Guest::call(p, 60, 0x80000900, dev, 778, out) == -3);
    p.uid = 500;
    p.capabilities[0] = 0;
    assert(Guest::call(p, 60, 0x80000900, dev, 500, out) == -1);
    assert(Guest::call(p, 60, 0x80000700, dev, 501, out) == -1);
}

static void truncateFiles(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto path = g.text("/data/journal"), alias = g.text("/data/symlink", 64);
    auto fd = Guest::call(p, 56, -100, path, 66, 0600);
    assert(fd >= 0 && Guest::call(p, 64, fd, g.text("abcdef", 128), 6) == 6);
    assert(Guest::call(p, 36, path, -100, alias) == 0);
    assert(Guest::call(p, 45, alias, 2) == 0 && Guest::call(p, 62, fd, 0, 1) == 6);
    assert(Guest::call(p, 46, fd, 5) == 0);
    assert(Guest::call(p, 67, fd, Guest::buffer + 256, 6, 0) == 5);
    assert(memcmp(p.pointer(Guest::buffer + 256, Read), "ab\0\0\0", 5) == 0);
    assert(Guest::call(p, 45, path, -1) == -22);
    assert(Guest::call(p, 45, g.text("/data", 128), 2) == -21);
}

static void closeRange(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    assert(Guest::call(p, 23, 1) == 3 && Guest::call(p, 24, 1, 50) == 50);
    auto &child = *g.kernel.tasks.at((int)Guest::call(p, 220, 0x400 | 17));
    assert(Guest::call(child, 436, 3, 1) == -22);
    assert(Guest::call(child, 436, 3, ~0u, 6) == 0); // unshare, mark close-on-exec
    assert(Guest::call(child, 25, 50, 1) == 1 && Guest::call(p, 25, 50, 1) == 0);
    assert(Guest::call(child, 436, 4, ~0u) == 0);
    assert(child.table->get(3) && !child.table->get(50) && p.table->get(50));
    assert(Guest::call(child, 436, 3, 3) == 0 && child.table->closeOnExec.empty());
}

// Reproduce the installer lookups from Droidmony tests/access.c.
static void accessChecks(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    auto root = Guest::call(p, 56, -100, g.text("/data"), 0x4000);
    auto file = g.text("f", 64), link = g.text("l", 128);
    auto fd = Guest::call(p, 56, root, file, 66, 0600);
    assert(fd >= 0 && Guest::call(p, 36, g.text("missing", 192), root, link) == 0);
    assert(Guest::call(p, 439, root, link, 0, 0x100) == 0);
    assert(Guest::call(p, 439, root, link) == -2);
    assert(Guest::call(p, 439, root, file, 6, 0x100) == 0);
    assert(Guest::call(p, 439, root, file, 1, 0x100) == -13);
    assert(Guest::call(p, 439, root, file, 0, 0x8000) == -22);
    assert(Guest::call(p, 48, 500, file) == -9 && Guest::call(p, 48, fd, file) == -20);
    assert(Guest::call(p, 439, fd, g.text("", 256), 0, 0x1000) == 0);
    auto absent = g.text("/system/bin/swiftmony-missing", 320);
    assert(Guest::call(p, 56, -100, absent) == -2);
    assert(Guest::call(p, 78, -100, absent, Guest::buffer + 512, 32) == -2);
    assert(Guest::call(p, 79, -100, absent, Guest::buffer + 512) == -2);
    assert(Guest::call(p, 48, -100, g.text("/system/bin/init/child", 320)) == -20);
    p.uid = 100;
    assert(Guest::call(p, 48, root, file, 4) == -13);
}

static void pathResolution(const char *firmware) {
    Guest g(firmware);
    auto &p = g.p;
    const u64 how = Guest::buffer + 512;
    auto dir = Guest::call(p, 56, -100, g.text("/data"), 0x204000);
    assert(dir >= 0 && Guest::call(p, 63, dir, how, 1) == -9);
    auto open = [&](const char *name, u64 flags, u64 resolve, u64 size = 24) {
        u64 args[] = {flags, flags & 64 ? 0600ull : 0, resolve, 1};
        p.put(how, args, sizeof args);
        return Guest::call(p, 437, dir, g.text(name), how, size);
    };
    assert(open("test", 66, 8) >= 0 && open("test", 0, 32) >= 0);
    assert(open("/test", 0, 16) >= 0 && open("/test", 0, 8) == -18);
    assert(open("../data/test", 0, 8) == -18);
    assert(open("../tmp", 0, 1) == -18);
    assert(open("test/child", 0, 0) == -20);
    assert(open("test", 0, 0, 16) == -22 && open("test", 0, 0, 32) == -7);
    assert(Guest::call(p, 36, g.text("test"), dir, g.text("link", 128)) == 0);
    assert(open("link", 0, 4) == -40 && open("link", 0, 8) >= 0);
    auto link = open("link", 0x208000, 4);
    assert(link >= 0 && Guest::call(p, 78, link, g.text(""), how, 4) == 4);
    assert(memcmp(p.pointer(how, Read), "test", 4) == 0);
    assert(Guest::call(p, 25, link, 4, 2) == -9);
    assert(open("/proc/self/fd/0", 0, 2) == -40);
}

void filesystemTests(const char *firmware) {
    firmwareReads(firmware);
    hardLinks(firmware);
    storageQuota(firmware);
    truncateFiles(firmware);
    closeRange(firmware);
    accessChecks(firmware);
    pathResolution(firmware);
}
