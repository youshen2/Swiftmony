// Implements the arm64emu-user CPU hooks using isolated guest pages.
#include "Memory.hpp"
#include <utility>

extern "C" {
int g_dbg = 0, g_trace = 0;
void systrace_svc(CPU *) {}
void timer_update(Machine *) {}
bool smccc_conduit(CPU *, bool) { return false; }
u64 gt_count(CPU *cpu, bool) { return cpu->m->counterOrigin + cpu->m->sliceNanoseconds(); }

void cpu_unpack_spsr(CPU *c, u32 status) { c->nzcv = status & 0xf0000000; }
void exception_take(CPU *c, ExcKind, u64 esr, u64 far, u64 pc) {
    c->m->exception = 1 + (unsigned)(esr >> 26);
    c->m->faultAddress = far;
    c->pc = pc;
    c->excl_valid = false;
}
void cpu_raise_sync(CPU *c, u64 esr, u64 far) { exception_take(c, EXC_SYNC, esr, far, c->cur_insn_pc); }

void *mem_host_ptr(CPU *c, u64 addr, unsigned len, AccType type) {
    if (len > pageSize - addr % pageSize)
        return nullptr;
    return c->m->pointer(addr, (1 << type));
}
const u8 *mem_cached_code(CPU *c, u64 pc) {
    if ((pc & 3) || pc == signalReturnPC)
        return nullptr;
    auto base = down(pc);
    auto &vm = *c->m->vm;
    const auto &slot = vm.cache[vm.index(base)];
    if (!base || slot.base != base || !(slot.protection & Execute) || !slot.stableCode())
        return nullptr;
    return slot.page;
}
static bool accessBytes(CPU *c, u64 addr, void *data, unsigned n, bool store) {
    // Scalar and vector loads normally stay within one guest page. Keep the
    // split-page transfer for the unaligned case at a mapping boundary.
    if (auto *p = mem_host_ptr(c, addr, n, store ? ACC_WRITE : ACC_READ)) {
        auto copy = [&](unsigned size) {
            if (store)
                memcpy(p, data, size);
            else
                memcpy(data, p, size);
        };
        switch (n) {
        case 8:
            copy(8);
            break;
        case 4:
            copy(4);
            break;
        case 1:
            copy(1);
            break;
        case 2:
            copy(2);
            break;
        case 16:
            copy(16);
            break;
        default:
            copy(n);
        }
        return true;
    }
    if (c->m->transfer(addr, data, n, store, store ? Write : Read))
        return true;
    cpu_raise_sync(c, esr_make(EC_DABORT_LOWER, iss_dabort(store, FSC_TRANS_L3)), addr);
    return false;
}
bool mem_read(CPU *c, u64 addr, unsigned n, u64 *out) {
    *out = 0;
    return n <= 8 && accessBytes(c, addr, out, n, false);
}
bool mem_write(CPU *c, u64 addr, unsigned n, u64 value) {
    return n <= 8 && accessBytes(c, addr, &value, n, true);
}
bool mem_read128(CPU *c, u64 addr, V128 *out) { return accessBytes(c, addr, out, 16, false); }
bool mem_write128(CPU *c, u64 addr, const V128 *value) {
    return accessBytes(c, addr, const_cast<V128 *>(value), 16, true);
}
}

void AddressSpace::split(u64 at) {
    auto next = regions.lower_bound(at);
    if (next == regions.begin())
        return;
    auto prev = std::prev(next);
    if (prev->second.end <= at)
        return;
    Region right = prev->second;
    right.offset += at - prev->first;
    prev->second.end = at;
    regions.emplace_hint(next, at, std::move(right));
}

// A renderer touches a much larger working set than a service. Switch
// all three arrays together at its first GPU syscall, outside native code.
void AddressSpace::expandTranslations() {
    constexpr size_t count = 4 * A64_DTLB_ENTRIES;
    if (cache.size() == count)
        return;
    std::vector<Translation> first(count), second(count);
    std::vector<FastSet> tags(count);
    cache.swap(first);
    alternate.swap(second);
    fast.swap(tags);
    indexMask = count - 1;
}

void AddressSpace::invalidate(const Storage *file) {
    for (size_t i = 0; i < cache.size(); ++i) {
        if (cache[i].file == file) {
            cache[i] = {};
            fast[i].first = {};
        }
        if (alternate[i].file == file) {
            alternate[i] = {};
            fast[i].second = {};
        }
    }
}

void AddressSpace::invalidate(u64 at, u64 end) {
    // A large mmap can cover every set without touching any cached page.
    // Visit each slot at most once, using the size of its own table.
    auto affected = [&](u64 base) { return base >= at && base < end; };
    auto limit = std::min(end, at + cache.size() * pageSize);
    for (auto address = at; address < limit; address += pageSize) {
        auto i = index(address);
        if (affected(alternate[i].base)) {
            alternate[i] = {};
            fast[i].second = {};
        }
        if (affected(cache[i].base)) {
            cache[i] = std::exchange(alternate[i], {});
            fast[i].first = std::exchange(fast[i].second, {});
        }
    }
    limit = std::min(end, at + executable.size() * pageSize);
    for (auto address = at; address < limit; address += pageSize) {
        auto &code = executable[(address >> 12) % executable.size()];
        if (affected(code.second.base))
            code.second = {};
        if (affected(code.first.base))
            code.first = std::exchange(code.second, {});
    }
}

void AddressSpace::PrivatePages::insert(u64 base, std::shared_ptr<Page> page) {
    auto &leaf = table[key(base)];
    if (!leaf)
        leaf = std::make_shared<Leaf>();
    else
        detach(leaf);
    leaf->frames[index(base)] = std::move(page);
    ++leaf->used;
    ++count;
}

// mremap prepares an empty, disjoint destination before moving pages.
void AddressSpace::PrivatePages::discard(u64 at, u64 end, u64 moveTo) {
    for (auto it = table.lower_bound(key(at)); it != table.end() && it->first < end;) {
        auto &[base, leaf] = *it;
        if (!moveTo && at <= base && end >= base + span) {
            count -= leaf->used;
            it = table.erase(it);
            continue;
        }
        for (u64 p = std::max(at, base); p < std::min(end, base + span); p += pageSize) {
            if (!leaf->frames[index(p)])
                continue;
            detach(leaf);
            auto &frame = leaf->frames[index(p)];
            if (moveTo)
                insert(moveTo + (p - at), std::move(frame));
            else
                frame.reset();
            --leaf->used;
            --count;
        }
        if (!leaf->used)
            it = table.erase(it);
        else
            ++it;
    }
}

void AddressSpace::unmap(u64 at, u64 end) {
    auto next = regions.lower_bound(end);
    if (next == regions.begin() || std::prev(next)->second.end <= at)
        return;
    invalidate(at, end);
    split(at);
    split(end);
    regions.erase(regions.lower_bound(at), regions.lower_bound(end));
    modified.discard(at, end);
}

void AddressSpace::install(u64 at, Region region) {
    unmap(at, region.end);
    regions.emplace(at, std::move(region));
}

bool AddressSpace::protect(u64 at, u64 end, int protection) {
    invalidate(at, end);
    split(at);
    split(end);
    for (auto it = regions.lower_bound(at); at < end; ++it) {
        if (it == regions.end() || it->first != at)
            return false;
        if ((protection & Write) && it->second.shared && it->second.file &&
            (!it->second.mayWrite || (it->second.file->seals & 24)))
            return false;
        it->second.protection = protection;
        at = it->second.end;
    }
    return true;
}

std::shared_ptr<AddressSpace::Page> AddressSpace::copyPage(const u8 *source) const {
    auto page = new Page;
    memcpy(page->data, source, pageSize);
    *residentKiB += pageSize / 1024;
    // Hold the counter in the shared control block, including after fork.
    return {page, [usage = residentKiB](Page *p) {
        *usage -= pageSize / 1024;
        delete p;
    }};
}

u8 *AddressSpace::translate(u64 base, int prot, size_t index) {
    auto &slot = cache[index];
    auto &other = alternate[index];
    auto &tags = fast[index];
    if (base && other.base == base && (other.protection & prot) == prot) {
        std::swap(slot, other);
        std::swap(tags.first, tags.second);
        return slot.page;
    }
    // Publish both views together. A failed translation leaves both ways
    // intact, and a COW write replaces the read-only entry in its own way.
    auto publish = [&](Translation entry) {
        if (slot.base != base) {
            other = slot;
            tags.second = tags.first;
        }
        slot = entry;
        auto host = reinterpret_cast<uintptr_t>(entry.page);
        u64 tag = ~(base >> 12), bias = host - base;
        tags.first = (host & 7) ? FastPage{}
                                : FastPage{entry.protection & Read ? tag : 0, bias,
                                           (entry.protection & (Read | Write)) == (Read | Write) ? tag : 0, bias};
        return entry.page;
    };
    auto it = regions.upper_bound(base);
    if (it == regions.begin())
        return nullptr;
    auto &r = (--it)->second;
    if (base >= r.end || (r.protection & prot) != prot)
        return nullptr;
    auto page = modified.table.find(PrivatePages::key(base));
    auto slotIndex = PrivatePages::index(base);
    if (page != modified.table.end() && page->second->frames[slotIndex]) {
        auto &leaf = page->second;
        if (prot & Write)
            PrivatePages::detach(leaf);
        auto &frame = leaf->frames[slotIndex];
        if ((prot & Write) && frame.use_count() > 1)
            frame = copyPage(frame->data);
        bool exclusive = leaf.use_count() == 1 && frame.use_count() == 1;
        return publish({base, exclusive ? r.protection : r.protection & ~Write,
                        bool(r.protection & Write), frame->data, nullptr});
    }
    alignas(16) static u8 zero[pageSize]{};
    u64 off = r.offset + (base - it->first);
    auto *source = zero;
    if (r.file) {
        if (off >= r.file->length)
            return nullptr;
        try {
            source = r.file->bytes.data(off, pageSize);
        } catch (const std::exception &) {
            // A failed image read is a guest memory fault, including inside JIT helpers.
            return nullptr;
        }
    }
    if (r.shared || !(prot & Write)) {
        auto backing = r.file && r.file->available ? r.file.get() : nullptr;
        if (backing) {
            if (!onResize)
                onResize = std::make_shared<Storage::Invalidate>([this](const Storage *file) { invalidate(file); });
            backing->watch(onResize);
        }
        Translation entry{base, r.shared ? r.protection : r.protection & ~Write, bool(r.protection & Write),
                          source, backing};
        if (r.file && r.file->imagePage && !r.shared && !entry.writable)
            entry.imagePage = r.file->imagePage + off / pageSize;
        return publish(entry);
    }
    auto data = copyPage(source);
    auto *bytes = data->data;
    modified.insert(base, std::move(data));
    return publish({base, r.protection, true, bytes, nullptr});
}
