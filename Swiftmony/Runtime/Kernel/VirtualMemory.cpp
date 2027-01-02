#include "Process.hpp"
#include "Binder.hpp"

s64 Process::memoryCall() {
    auto x = cpu.x;
    auto &space = *vm;
    u64 address = x[0], length = x[1];
    if (x[8] == 214) {
        if (address >= 0x60000000 && address < 0x80000000) {
            if (up(address) > up(space.heap))
                map(up(space.heap), up(address) - up(space.heap), Read | Write);
            else if (up(address) < up(space.heap))
                space.unmap(up(address), up(space.heap));
            space.heap = address;
        }
        return space.heap;
    }
    if (x[8] == 233 && !length)
        return address % pageSize ? -22 : 0;
    if (!length || address >= lastAddress || length > lastAddress - address)
        return -22;
    auto end = up(address + length);
    auto available = [&](u64 base, u64 n) {
        if (base < 0x10000 || base >= lastAddress || n > lastAddress - base)
            return false;
        auto it = space.regions.lower_bound(base + n);
        return it == space.regions.begin() || std::prev(it)->second.end <= base;
    };
    auto allocate = [&](u64 n) -> u64 {
        n = up(n);
        u64 base = space.nextMap;
        auto it = space.regions.upper_bound(base);
        if (it != space.regions.begin())
            base = std::max(base, std::prev(it)->second.end);
        for (; it != space.regions.end(); ++it) {
            if (it->first >= base && it->first - base >= n)
                break;
            base = std::max(base, it->second.end);
        }
        if (base >= lastAddress - pageSize || n > lastAddress - pageSize - base)
            return 0;
        space.nextMap = base + n + pageSize;
        return base;
    };
    if (x[8] == 222) {
        bool shared = x[3] & 1;
        bool anonymous = x[3] & 0x20;
        if (!(x[3] & (0x10 | 0x100000)))
            address = available(down(address), up(length)) ? down(address) : allocate(length);
        if (address % pageSize || address < pageSize || (!anonymous && x[5] % pageSize))
            return -22;
        if ((x[3] & 0x100000) && !available(address, up(length)))
            return -17;
        AddressSpace::Region region{address + up(length), (int)x[2] & 7, shared, nullptr, 0, {}};
        if (!anonymous) {
            auto d = table->get((int)x[4]);
            if (!d || (d->flags & 0x200000))
                return -9;
            if (d->binderIndex >= 0)
                return kernel->binder(d->binderIndex).map(*this, address, up(length));
            if (x[5] > UINT64_MAX - up(length))
                return -75;
            if (!d->bytes && !d->file.read)
                return -19;
            region.file = contents(*d);
            if ((region.protection & region.file->access) != region.protection)
                return -13;
            if (shared && (x[2] & Write) && (region.file->seals & 24))
                return -1;
            region.offset = x[5];
            region.path = d->file.path;
            region.mayWrite = !shared || (d->writable() && !region.file->imagePage);
            if ((x[2] & Write) && !region.mayWrite)
                return -13;
        } else if (shared) {
            region.file = std::make_shared<Storage>(scratch->available);
            if (!region.file->resize(length))
                return -12;
        }
        space.install(address, std::move(region));
        return address;
    }
    if (address % pageSize)
        return -22;
    switch (x[8]) {
    case 215:
        space.unmap(address, end);
        return 0;
    case 216: {
        if (!x[2] || x[2] > lastAddress - pageSize)
            return -22;
        auto newSize = up(x[2]);
        space.split(address);
        auto it = space.regions.find(address);
        if (it == space.regions.end() || it->second.end < end)
            return -14;
        u64 dest = address;
        if (x[3] & 2) {
            dest = x[4];
            if (dest % pageSize || !dest || dest > lastAddress - newSize ||
                (dest < end && dest + newSize > address))
                return -22;
        } else if (newSize > up(length)) {
            if (!(x[3] & 1))
                return -12;
            dest = allocate(newSize);
            if (!dest)
                return -12;
        } else {
            space.unmap(address + newSize, end);
            return address;
        }
        auto moved = it->second;
        moved.end = dest + newSize;
        space.install(dest, std::move(moved));
        space.modified.discard(address, std::min(end, address + newSize), dest);
        space.unmap(address, end);
        return dest;
    }
    case 226:
        return space.protect(address, end, (int)x[2] & 7) ? 0 : -12;
    case 227:
        return 0; // Shared file mappings are coherent without a writeback pass.
    case 233:
        if (x[2] == 4 || x[2] == 8) { // MADV_DONTNEED / MADV_FREE
            // Guest pages have no swap queue. Reclaim MADV_FREE pages
            // immediately and let the next access fault in zeroes.
            bool gap = false;
            auto it = space.regions.upper_bound(address);
            if (it != space.regions.begin() && std::prev(it)->second.end > address)
                --it;
            while (address < end && it != space.regions.end() && it->first < end) {
                auto &r = it->second;
                if (x[2] == 8 && (r.shared || r.file))
                    return -22;
                if (it->first > address)
                    gap = true;
                auto start = std::max(address, it->first);
                address = std::min(end, r.end);
                space.invalidate(start, address);
                space.modified.discard(start, address);
                ++it;
            }
            if (gap || address < end)
                return -12;
        }
        return 0;
    }
    return -38;
}
