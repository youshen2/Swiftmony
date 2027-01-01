// OpenHarmony access_token_id, token_setproc SPM v1 guest ABI.
// Permission records are supplied by the guest's init and access token service.
#include "Process.hpp"

namespace {
struct Record {
    u32 version, uid, token, attr, index, nameLength;
    u64 nameOffset;
    u16 apl, distribution;
    u32 idType;
    u64 owner;
    u32 permissionLength, extraLength;
    u64 permissionOffset, extraOffset, content;
    u32 reserved[32];
    bool operator==(const Record &) const = default;
};
static_assert(sizeof(Record) == 208);
struct Entry {
    Record record;
    File::Bytes name, permissions, extra;
    bool operator==(const Entry &) const = default;
};
using Counts = std::map<std::pair<u32, u32>, u64>;
} // namespace

struct PermissionStore {
    std::map<u32, Entry> entries;
    Counts users, tokens;
};

s64 Process::permissionCall(int op, u64 arg) {
    if (op == 25) {
        u32 version = 1;
        put(arg, &version, 4);
        return 0;
    }
    bool manager = !uid || label == "u:r:accesstoken_service:s0";
    if (!manager && (op < 20 || (op != 21 && op != 23)))
        return -1;
    if (!kernel->spm)
        kernel->spm = std::make_shared<PermissionStore>();
    auto &store = *kernel->spm;
    if (op == 16 || op == 17) {
        auto count = get<u8>(arg);
        if (!count || count > 50)
            return -22;
        for (u8 i = 0; i < count; ++i) {
            put(arg + 1, &i, 1);
            auto record = get<Record>(arg + 8 + i * sizeof(Record));
            if (record.version != 1 || !record.token || record.nameLength > 4096 ||
                record.permissionLength > 16384 || record.extraLength > (1u << 20))
                return -22;
            auto read = [&](u64 offset, u32 length) {
                File::Bytes bytes(length);
                if (length && !transfer(record.content + offset, bytes.data(), length, false, Read))
                    throw std::out_of_range("SPM");
                return bytes;
            };
            Entry entry{record, read(record.nameOffset, record.nameLength),
                        read(record.permissionOffset, record.permissionLength),
                        read(record.extraOffset, record.extraLength)};
            entry.record.content = 0;
            if (op == 16 && store.entries.contains(record.token)) {
                if (store.entries.at(record.token) != entry)
                    return -17;
                continue;
            }
            store.entries[record.token] = std::move(entry);
        }
        return 0;
    }
    auto id = get<u32>(arg);
    if (op == 18) {
        auto it = store.entries.find(id);
        if (it == store.entries.end())
            return -2;
        auto &entry = it->second;
        auto query = get<Record>(arg + 8), result = entry.record;
        if (result.nameLength > query.nameLength || result.permissionLength > query.permissionLength ||
            result.extraLength > query.extraLength)
            return -28;
        result.content = query.content;
        result.nameOffset = query.nameOffset;
        result.permissionOffset = query.permissionOffset;
        result.extraOffset = query.extraOffset;
        if (!entry.name.empty())
            put(result.content + result.nameOffset, entry.name.data(), entry.name.size());
        if (!entry.permissions.empty())
            put(result.content + result.permissionOffset, entry.permissions.data(), entry.permissions.size());
        if (!entry.extra.empty())
            put(result.content + result.extraOffset, entry.extra.data(), entry.extra.size());
        put(arg + 8, &result, sizeof result);
        return 0;
    }
    if (op == 19)
        return store.entries.erase(id) ? 0 : -2;
    if (op == 24) {
        auto belongs = [&](auto &item) { return item.first.second == id; };
        std::erase_if(store.users, belongs);
        std::erase_if(store.tokens, belongs);
        return 0;
    }
    auto &counts = op < 22 ? store.users : store.tokens;
    if (op == 20 || op == 22) {
        auto key = std::make_pair(get<u32>(arg + 4), get<u32>(arg + 8));
        if ((u8)id == 1)
            ++counts[key];
        else if ((u8)id == 2) {
            auto it = counts.find(key);
            if (it == counts.end())
                return -2;
            if (!--it->second)
                counts.erase(it);
        } else
            return -22;
    } else {
        u64 count = 0;
        for (auto &[key, value] : counts)
            if (key.first == id)
                count += value;
        put(arg + 8, &count, sizeof count);
    }
    return 0;
}
