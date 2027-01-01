// All identities, labels and permissions are scoped to one guest boot.
#include "Process.hpp"
#include <utility>

s64 Process::identityCall() {
    auto x = cpu.x;
    auto change = [&](int &old, int value) {
        if (value == -1)
            return 0;
        if (uid && value != old)
            return -1;
        old = value;
        return 0;
    };
    switch (x[8]) {
    case 90:
    case 91: {
        auto version = get<u32>(x[0]);
        u32 latest = 0x20080522;
        if (version != latest && version != 0x20071026 && version != 0x19980330) {
            put(x[0], &latest, 4);
            return -22;
        }
        size_t length = version == 0x19980330 ? 12 : 24;
        if (x[8] == 90)
            put(x[1], capabilities.data(), length);
        else {
            auto next = capabilities;
            if (!transfer(x[1], next.data(), length, false, Read))
                return -14;
            for (int k : {0, 3})
                if ((next[k] & ~next[k + 1]) || (next[k + 1] & ~capabilities[k + 1]))
                    return -1;
            capabilities = next;
        }
        return 0;
    }
    case 160: {
        char u[6][65] = {"Linux", "", "5.10.0", "Swiftmony", "aarch64", ""};
        memcpy(u[1], uts->hostname.data(), uts->hostname.size());
        memcpy(u[5], uts->domain.data(), uts->domain.size());
        put(x[0], u, sizeof u);
        return 0;
    }
    case 161:
    case 162: {
        if (!(capabilities[0] & (1u << 21)))
            return -1;
        if (x[1] > 64)
            return -22;
        std::string name(x[1], 0);
        if (!transfer(x[0], name.data(), name.size(), false, Read))
            return -14;
        (x[8] == 161 ? uts->hostname : uts->domain) = name;
        return 0;
    }
    case 219: {
        // KEYCTL_GET_KEYRING_ID. Only guest identifiers are allocated.
        if (x[0] != 0)
            return -95;
        int id = (int)x[1];
        if (id > 0)
            return id == sessionRing || id == threadRing || id == group->processRing ? id : -126;
        if (id < -3 || !id)
            return -126;
        auto &ring = id == -1 ? threadRing : id == -2 ? group->processRing : sessionRing;
        if (!ring && x[2])
            ring = kernel->nextRing++;
        return ring ? ring : -126;
    }
    case 143:
    case 149:
        return change(gid, (int)x[1]);
    case 144:
        return change(gid, (int)x[0]);
    case 145:
    case 147:
        return change(uid, (int)x[1]);
    case 146:
        return change(uid, (int)x[0]);
    case 148:
    case 150: {
        int id = x[8] == 148 ? uid : gid;
        for (int i = 0; i < 3; ++i)
            put(x[i], &id, 4);
        return 0;
    }
    case 151:
        return uid;
    case 152:
        return gid;
    case 158:
        if (x[0]) {
            if (x[0] < groups.size())
                return -22;
            put(x[1], groups.data(), groups.size() * 4);
        }
        return groups.size();
    case 159:
        if (x[0] > 65536)
            return -22;
        if (uid)
            return -1;
        groups.resize(x[0]);
        return transfer(x[1], groups.data(), groups.size() * 4, false, Read) ? 0 : -14;
    }
    switch (x[0]) {
    case 1:
        parentDeath = (int)x[1];
        return 0;
    case 2:
        put(x[1], &parentDeath, 4);
        return 0;
    case 3:
        return group->dumpable;
    case 4:
        if (x[1] > 1)
            return -22;
        group->dumpable = (int)x[1];
        return 0;
    case 7:
        return !!(secureBits & 16);
    case 8:
        secureBits = (secureBits & ~16u) | (x[1] ? 16 : 0);
        return 0;
    case 15:
        threadName = stringAt(x[1]).substr(0, 15);
        if (pid == tid)
            group->name = threadName;
        return 0;
    case 16: {
        char name[16]{};
        memcpy(name, threadName.data(), threadName.size());
        put(x[1], name, sizeof name);
        return 0;
    }
    case 21:
        return filter ? 2 : 0;
    case 22:
        if (x[1] != 2)
            return -22;
        return configureFilter(1, 0, x[2]);
    case 23:
    case 24:
        if (x[1] > 40)
            return -22;
        if (x[0] == 23)
            return (boundingSet >> x[1]) & 1;
        boundingSet &= ~(1ull << x[1]);
        return 0;
    case 27:
        return secureBits;
    case 28:
        if (uid || ((secureBits ^ x[1]) & ((secureBits & 0xaa) >> 1)))
            return -1;
        secureBits = (u32)x[1];
        return 0;
    case 29: // PR_SET_TIMERSLACK
        timerSlack = x[1] ? x[1] : defaultTimerSlack;
        return 0;
    case 30: // PR_GET_TIMERSLACK
        return timerSlack;
    case 38:
        if (x[1] != 1)
            return -22;
        noNewPrivileges = true;
        return 0;
    case 39:
        return noNewPrivileges;
    case 47:
        if (x[1] == 4) {
            ambient = 0;
            return 0;
        }
        if (x[2] > 40)
            return -22;
        if (x[1] == 1)
            return (ambient >> x[2]) & 1;
        if (x[1] == 2) {
            int k = x[2] >= 32 ? 3 : 0;
            if (!(capabilities[k + 1] & capabilities[k + 2] & (1u << (x[2] % 32))))
                return -1;
            ambient |= 1ull << x[2];
        } else if (x[1] == 3)
            ambient &= ~(1ull << x[2]);
        else
            return -22;
        return 0;
    case 0x53564d41: {
        if (x[1] || x[2] % pageSize || x[2] >= lastAddress || x[3] > lastAddress - x[2])
            return -22;
        auto name = x[4] ? "[anon:" + stringAt(x[4]) + "]" : "";
        vm->split(x[2]);
        vm->split(up(x[2] + x[3]));
        for (auto it = vm->regions.lower_bound(x[2]); it != vm->regions.end() && it->first < x[2] + x[3];
             ++it)
            if (!it->second.file)
                it->second.path = name;
        return 0;
    }
    default:
        return -22;
    }
}

s64 Process::tokenCall(u32 request, u64 arg) {
    if ((request >> 8 & 255) != 'A')
        return -25;
    auto &permissions = kernel->permissions;
    int op = request & 255;
    if (op >= 16 && op <= 25)
        return permissionCall(op, arg);
    if ((op == 5 || op == 6 || op == 8) && uid && label != "u:r:accesstoken_service:s0")
        return -1;
    switch (op) {
    case 1:
    case 3: {
        auto value = op == 1 ? token() : firstToken;
        put(arg, &value, 8);
        return 0;
    }
    case 2:
        if (tid == pid) {
            group->token = get<u64>(arg);
            threadToken = 0;
        } else
            threadToken = get<u64>(arg);
        return 0;
    case 4:
        firstToken = get<u64>(arg);
        return 0;
    case 5:
        permissions[get<u32>(arg)] = get<std::array<u32, 64>>(arg + 4);
        return 0;
    case 6:
        permissions.erase(get<u32>(arg));
        return 0;
    case 7:
    case 8: {
        u32 item = get<u32>(arg), index = get<u32>(arg + 4);
        if (index >= 2048)
            return -22;
        auto it = permissions.find(item);
        if (it == permissions.end())
            return op == 7 ? 0 : -61;
        u32 &word = it->second[index / 32], bit = 1u << (index % 32);
        if (op == 7)
            return !!(word & bit);
        word = get<u8>(arg + 8) ? word | bit : word & ~bit;
        return 0;
    }
    default:
        return -25;
    }
}

int Process::createNode(const std::string &path, u32 mode) {
    if (!S_ISLNK(mode))
        mode &= ~mask;
    if (int error = scratch->add(path, mode))
        return error;
    auto &entry = *scratch->nodes.at(path);
    entry.uid = uid;
    entry.gid = gid;
    auto now = kernel->clock(0);
    entry.accessed = entry.modified = entry.changed = {(long)(now / 1000000000), (long)(now % 1000000000)};
    constexpr auto key = "security.selinux";
    if (!fileLabel.empty()) {
        entry.attributes[key] =
            File::Bytes(fileLabel.c_str(), fileLabel.c_str() + fileLabel.size() + 1);
    } else if (auto parent = scratch->inode(Scratch::parent(path))) {
        auto label = parent->attributes.find(key);
        if (label != parent->attributes.end())
            entry.attributes[key] = label->second;
    }
    return 0;
}

s64 Process::xattrCall() {
    auto x = cpu.x;
    int nr = (int)x[8];
    int op = (nr - 5) / 3, which = (nr - 5) % 3;
    auto handle = which == 2 ? table->get((int)x[0]) : nullptr;
    if (which == 2 && (!handle || (handle->flags & 0x200000)))
        return -9;
    auto path = handle ? handle->file.path : openFile(resolve(-100, x[0]), which == 0).path;
    auto inode = handle ? handle->inode : scratch->inode(path);
    auto &attributes = inode ? inode->attributes : scratch->imageAttributes[path];
    auto give = [&](const File::Bytes &bytes, int index) -> s64 {
        if (x[index + 1]) {
            if (x[index + 1] < bytes.size())
                return -34;
            put(x[index], bytes.data(), bytes.size());
        }
        return bytes.size();
    };
    if (op == 2) {
        File::Bytes list;
        for (auto &[name, _] : attributes)
            list.insert(list.end(), name.c_str(), name.c_str() + name.size() + 1);
        return give(list, 1);
    }
    auto name = stringAt(x[1]);
    if (op == 3)
        return attributes.erase(name) ? 0 : -61;
    if (op == 1) {
        auto it = attributes.find(name);
        if (it != attributes.end())
            return give(it->second, 2);
        // The initial file SID from the guest policy is visible even before
        // restorecon assigns the package-specific type and MCS categories.
        if (name == "security.selinux") {
            static constexpr char initial[] = "u:object_r:unlabeled:s0";
            static const File::Bytes context(initial, initial + sizeof initial);
            return give(context, 2);
        }
        return -61;
    }
    if (x[3] > 65536)
        return -7;
    bool exists = attributes.contains(name);
    if (x[4] & 1 && exists)
        return -17;
    if (x[4] & 2 && !exists)
        return -61;
    File::Bytes value(x[3]);
    if (!transfer(x[2], value.data(), x[3], false, Read))
        return -14;
    attributes[name] = std::move(value);
    return 0;
}
