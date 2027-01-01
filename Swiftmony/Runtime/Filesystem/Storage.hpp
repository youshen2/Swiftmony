#pragma once
#include "Volume.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>

constexpr uint64_t pageSize = 4096, lastAddress = 1ull << 48;
constexpr uint64_t down(uint64_t n) { return n & ~(pageSize - 1); }
constexpr uint64_t up(uint64_t n) { return down(n + pageSize - 1); }

// Large guest files use unlinked temporary mappings in the app's own directory.
// The guest never supplies a host path or owns a host file descriptor.
class PageData {
    struct Source {
        decltype(File::readRange) read;
        std::vector<bool> loaded;
    };
    std::unique_ptr<Source> source;
    File::Bytes small;
    uint8_t *mapping = nullptr;
    size_t capacity = 0;
    bool disk;
    struct Writer {
        std::function<void()> commit;
        std::function<bool()> ready;
    };
    mutable std::unique_ptr<Writer> writer;
    void release();
    void fill(size_t offset, size_t count) const;

  public:
    explicit PageData(bool useDisk) : disk(useDisk) {}
    PageData(const PageData &) = delete;
    ~PageData() { release(); }
    // Producers and consumers share the guest execution thread. Drain
    // before exposing a pointer or moving the allocation.
    bool writeReady() const { return !writer || !writer->ready || writer->ready(); }
    void finishWrite() const {
        if (writer)
            std::exchange(writer, nullptr)->commit();
    }
    void deferWrite(std::function<void()> write, std::function<bool()> ready = {}) {
        finishWrite();
        writer = std::make_unique<Writer>(std::move(write), std::move(ready));
    }
    const uint8_t *data(size_t offset = 0, size_t count = SIZE_MAX) const {
        finishWrite();
        if (source)
            fill(offset, count);
        return (mapping ? mapping : small.data()) + offset;
    }
    uint8_t *data(size_t offset = 0, size_t count = SIZE_MAX) {
        return const_cast<uint8_t *>(static_cast<const PageData &>(*this).data(offset, count));
    }
    bool resize(size_t oldSize, size_t newSize);
    void load(File::Bytes data);
    void load(const File &file);
};

// An open inode, independent of directory entries and descriptors. A partial last page
// is zero-filled. MAP_SHARED, read and write all refer to these same bytes.
struct Storage {
    // A fresh identity for each immutable image page, independent of the
    // allocator reusing its address when an ELF is unloaded.
    uint64_t imagePage = 0;
    // Only address spaces with cached pointers subscribe. Resizing the backing
    // pages invalidates every alias, including reads through private mappings.
    using Invalidate = std::function<void(const Storage *)>;
    std::vector<std::weak_ptr<Invalidate>> mappings;
    void watch(const std::shared_ptr<Invalidate> &mapping);
    PageData bytes;
    std::map<uint32_t, File::Bytes> metadata;
    uint64_t length = 0;
    uint32_t seals = 0, access = 7;
    File::Bytes verityDigest;
    std::string name;
    std::shared_ptr<size_t> available;
    static uint64_t reservePages(uint64_t size) {
        static std::atomic<uint64_t> sequence{1};
        return sequence.fetch_add(up(size) / pageSize, std::memory_order_relaxed);
    }
    explicit Storage(File::Bytes data, bool disk = false)
        : imagePage(disk ? reservePages(data.size()) : 0), bytes(disk), length(data.size()) {
        bytes.load(std::move(data));
    }
    explicit Storage(const File &file) : imagePage(reservePages(file.size)), bytes(true), length(file.size) {
        bytes.load(file);
    }
    explicit Storage(std::shared_ptr<size_t> budget, bool disk = false)
        : bytes(disk), available(std::move(budget)) {}
    explicit Storage(size_t emptySize) : bytes(false), length(emptySize) {
        if (!bytes.resize(0, up(emptySize)))
            throw std::bad_alloc();
    }
    File::Bytes read() const {
        return length ? File::Bytes(bytes.data(), bytes.data() + length) : File::Bytes{};
    }
    Storage(const Storage &) = delete;
    ~Storage() {
        if (available)
            *available += up(length);
    }
    bool resize(uint64_t n) {
        if (!verityDigest.empty())
            return false;
        auto old = up(length);
        if (!available || n > old + *available || !bytes.resize(old, up(n)))
            return false;
        if (old != up(n) && !mappings.empty()) {
            for (auto &weak : mappings)
                if (auto invalidate = weak.lock())
                    (*invalidate)(this);
            mappings.clear();
        }
        *available = *available + old - up(n);
        if (n < length && n < up(n))
            memset(bytes.data() + n, 0, up(n) - n);
        length = n;
        return true;
    }
};
