#include "Storage.hpp"
#include <fcntl.h>
#include <filesystem>
#include <sys/mman.h>
#include <unistd.h>

namespace {
constexpr size_t threshold = 128 * 1024;
constexpr size_t chunkSize = 64 * 1024;

uint8_t *fileMapping(size_t size, const uint8_t *initial, size_t length) {
    std::error_code ec;
    auto path = (std::filesystem::temp_directory_path(ec) / "Swiftmony-XXXXXX").string();
    if (ec)
        return nullptr;
    int fd = mkstemp(path.data());
    if (fd < 0)
        return nullptr;
    // Only the mapping survives this call. Closing the app also frees the backing.
    unlink(path.c_str());
    struct Close {
        int fd;
        ~Close() { close(fd); }
    } closer{fd};
    if (ftruncate(fd, (off_t)size))
        return nullptr;
    size_t done = 0;
    while (done < length) {
        auto written = write(fd, initial + done, std::min<size_t>(length - done, 1 << 20));
        if (written <= 0)
            return nullptr;
        done += written;
    }
    auto ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return ptr == MAP_FAILED ? nullptr : (uint8_t *)ptr;
}
} // namespace
void PageData::release() {
    if (mapping) {
        munmap(mapping, capacity);
        mapping = nullptr;
        capacity = 0;
    }
}

void PageData::load(File::Bytes data) {
    auto size = up(data.size());
    if (disk && size >= threshold) {
        mapping = fileMapping(size, data.data(), data.size());
        if (mapping) {
            capacity = size;
            return;
        }
    }
    small = std::move(data);
    small.resize(size);
}

// Keep a stable base for the guest page cache, but only decompress the ranges
// touched by an mmap or read. ftruncate supplies the zero padding at EOF.
void PageData::load(const File &file) {
    capacity = up(file.size);
    mapping = fileMapping(capacity, nullptr, 0);
    if (!mapping) {
        load(file.read());
        return;
    }
    source = std::make_unique<Source>();
    source->read = file.readRange;
    source->loaded.resize((capacity + chunkSize - 1) / chunkSize);
}

void PageData::fill(size_t offset, size_t count) const {
    auto end = offset + std::min(count, capacity - offset);
    for (size_t i = offset / chunkSize; i * chunkSize < end; ++i) {
        if (source->loaded[i])
            continue;
        auto start = i * chunkSize;
        auto bytes = source->read(start, chunkSize);
        memcpy(mapping + start, bytes.data(), bytes.size());
        source->loaded[i] = true;
    }
}

void Storage::watch(const std::shared_ptr<Invalidate> &mapping) {
    for (auto &weak : mappings)
        if (weak.lock() == mapping)
            return;
    std::erase_if(mappings, [](auto &weak) { return weak.expired(); });
    mappings.emplace_back(mapping);
}

bool PageData::resize(size_t oldSize, size_t newSize) {
    finishWrite();
    if (oldSize == newSize)
        return true;
    if (!newSize) {
        release();
        File::Bytes{}.swap(small);
        return true;
    }
    if (!mapping && newSize < threshold) {
        small.resize(newSize);
        return true;
    }
    if (mapping && newSize <= capacity && newSize >= capacity / 4) {
        if (newSize < oldSize)
            memset(mapping + newSize, 0, oldSize - newSize);
        return true;
    }
    auto cap = std::max<size_t>(newSize, threshold);
    if (cap > oldSize && oldSize >= threshold)
        cap = std::max<size_t>(cap, up(oldSize + oldSize / 2));
    auto copy = std::min(oldSize, newSize);
    uint8_t *next;
    if (disk) {
        next = fileMapping(cap, data(), copy);
        if (!next)
            return false;
    } else {
        auto ptr = mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (ptr == MAP_FAILED)
            return false;
        next = (uint8_t *)ptr;
        if (copy)
            memcpy(next, data(), copy);
    }
    release();
    File::Bytes{}.swap(small);
    mapping = next;
    capacity = cap;
    return true;
}
