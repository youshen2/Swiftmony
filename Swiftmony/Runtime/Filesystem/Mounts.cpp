#include "../Kernel/Process.hpp"

namespace {
constexpr u64 newMount = 0x20000, newNetwork = 0x40000000;
constexpr u64 bindMount = 4096, recursive = 16384, remount = 32;
constexpr u64 propagation = 0x1e0000;

bool below(const std::string &name, const std::string &parent) {
    return parent == "/" || name == parent || (name.starts_with(parent) && name[parent.size()] == '/');
}
} // namespace

void Process::copyNamespace() {
    mounts = std::make_shared<MountNamespace>(*mounts);
    mounts->id = kernel->nextNamespace++;
}

std::string MountNamespace::backing(const std::string &name) const {
    if (mounts.empty())
        return name;
    std::string prefix = name;
    for (;;) {
        if (auto it = mounts.find(prefix); it != mounts.end()) {
            auto &base = it->second.backing;
            if (prefix == name)
                return base;
            return (base == "/" ? "" : base) + name.substr(prefix.size());
        }
        auto end = prefix.rfind('/');
        if (!end || end == prefix.npos)
            return name;
        prefix.resize(end);
    }
}

std::string MountNamespace::describe(const std::string &root) const {
    std::string list;
    for (const auto &[dest, entry] : mounts) {
        if (!below(dest, root))
            continue;
        auto source = entry.type == "bind" ? entry.backing : entry.type;
        if (!source.starts_with('/') && entry.type == "bind")
            source = "tmpfs";
        list += source + " " + (dest == root ? "/" : dest.substr(root.size())) + " " + entry.type +
                ((entry.flags & 1) ? " ro 0 0\n" : " rw 0 0\n");
    }
    return list;
}

// Resolve ".." and absolute links in the caller's root, including links that
// cross bind mounts. Keep user-visible names separate from shared file storage.
std::string Process::translate(const std::string &path, bool follow, std::string *visible, int depth) {
    if (depth > 40)
        throw std::system_error(ELOOP, std::generic_category());
    std::string name;
    for (size_t start = 1; start < path.size();) {
        auto end = path.find('/', start);
        auto part = path.substr(start, end - start);
        if (part == "..")
            name.resize(name.empty() ? 0 : name.rfind('/'));
        else if (!part.empty() && part != ".") {
            auto parentLength = name.size();
            name += "/" + part;
            if (follow || end != path.npos) {
                auto it = scratch->nodes.find(mounts->backing(directories->absolute(name)));
                if (it != scratch->nodes.end() && S_ISLNK(it->second->mode)) {
                    auto &b = *it->second->data;
                    std::string target((char *)b.bytes.data(), b.length);
                    if (!target.starts_with('/'))
                        target = name.substr(0, parentLength) + "/" + target;
                    if (end != path.npos)
                        target += path.substr(end);
                    return translate(target, follow, visible, depth + 1);
                }
            }
        }
        if (end == path.npos)
            break;
        start = end + 1;
    }
    if (name.empty())
        name = "/";
    if (visible)
        *visible = name;
    return mounts->backing(directories->absolute(name));
}

s64 Process::mountCall() {
    auto x = cpu.x;
    auto nr = x[8];
    if (nr == 97) {
        if (x[0] & ~(0x200 | 0x400 | newMount | newNetwork | UTSNamespace::flag))
            return -22;
        if ((x[0] & (newMount | newNetwork | UTSNamespace::flag)) && !(capabilities[0] & (1 << 21)))
            return -1;
        if (x[0] & (newMount | 0x200))
            directories = std::make_shared<Directories>(*directories);
        if (x[0] & 0x400)
            table = std::make_shared<DescriptorTable>(*table);
        if (x[0] & newMount)
            copyNamespace();
        if (x[0] & UTSNamespace::flag)
            copyUTS();
        if (x[0] & newNetwork)
            network = kernel->nextNamespace++;
        return 0;
    }
    if (!(capabilities[0] & (1 << (nr == 51 ? 18 : 21))))
        return -1;
    if (nr == 268) {
        auto d = table->get((int)x[0]);
        if (!d)
            return -9;
        if (d->utsNamespace && (!x[1] || x[1] == UTSNamespace::flag)) {
            uts = d->utsNamespace;
            return 0;
        }
        if (!d->mountNamespace || (x[1] && x[1] != newMount))
            return -22;
        mounts = d->mountNamespace;
        directories = std::make_shared<Directories>();
        directories->root = mounts->root;
        return 0;
    }
    std::string visible;
    auto path = resolve(-100, x[nr == 40 ? 1 : 0], true, &visible);
    auto dest = directories->absolute(visible);
    if (nr == 39) {
        if (dest == directories->root && directories->detachedRoot && (x[1] & 2)) {
            directories->detachedRoot = false;
            return 0;
        }
        if (!mounts->mounts.contains(dest))
            return -22;
        std::erase_if(mounts->mounts, [&](auto &item) { return below(item.first, dest); });
        return 0;
    }
    auto entry = openFile(path);
    if (nr == 41 || nr == 51) {
        if (!S_ISDIR(entry.mode))
            return -20;
        // appspawn uses the Linux pivot_root(".", ".") form followed by
        // umount2(".", MNT_DETACH). No reference to the old root is exposed.
        if (nr == 41 && (resolve(-100, x[1], true) != path || !mounts->mounts.contains(dest)))
            return -22;
        directories->root = dest == "/" ? "" : dest;
        if (nr == 41)
            mounts->root = directories->root;
        directories->cwd = "/";
        directories->detachedRoot = nr == 41;
        return 0;
    }
    auto flags = x[3];
    if ((flags & remount) || (!(flags & bindMount) && (flags & propagation))) {
        auto it = mounts->mounts.find(dest);
        if (it == mounts->mounts.end()) {
            if (dest != "/" && dest != "/system" && dest != "/vendor" && dest != "/data")
                return -22;
            it = mounts->mounts.emplace(dest, MountNamespace::Mount{path, "bind", 0}).first;
        }
        if (flags & remount)
            it->second.flags = flags;
        if (flags & propagation)
            it->second.flags = (it->second.flags & ~propagation) | (flags & propagation);
        return 0;
    }
    if (flags & bindMount) {
        std::string origin;
        auto backing = resolve(-100, x[0], true, &origin);
        auto source = openFile(backing);
        if (S_ISDIR(source.mode) != S_ISDIR(entry.mode))
            return -20;
        origin = directories->absolute(origin);
        if ((flags & recursive) && origin != dest) {
            std::map<std::string, MountNamespace::Mount> children;
            for (auto &[name, mount] : mounts->mounts)
                if (name != origin && below(name, origin))
                    children.emplace(dest + name.substr(origin.size()), mount);
            mounts->mounts.merge(children);
        }
        mounts->mounts[dest] = {source.path, "bind", flags};
        return 0;
    }
    auto type = x[2] ? stringAt(x[2]) : "";
    if (!S_ISDIR(entry.mode))
        return -20;
    if (type == "configfs") {
        // HMDFS and ShareFS publish per-bundle app IDs to the guest.
        for (auto dir : {"@config", "@config/hmdfs", "@config/sharefs"})
            scratch->nodes.try_emplace(dir, scratch->makeNode(S_IFDIR | 0755));
        mounts->mounts[dest] = {"@config", type, flags};
    } else if (type == "bpf") {
        scratch->nodes.try_emplace("@bpf", scratch->makeNode(S_IFDIR | 0755));
        mounts->mounts[dest] = {"@bpf", type, flags};
    } else if (type == "cgroup") {
        auto options = x[4] ? stringAt(x[4]) : std::string{};
        scratch->mountGroups(path, options);
        mounts->mounts[dest] = {path, type, flags};
    } else if (type == "tmpfs" || type == "ramfs") {
        auto key = "@mnt/" + std::to_string(kernel->nextMount++);
        scratch->nodes[key] = scratch->makeNode(entry.mode);
        mounts->mounts[dest] = {key, type, flags};
    } else if (type == "proc" || type == "sysfs" || type == "devpts" || type == "selinuxfs") {
        std::string source = type == "proc"     ? "/proc"
                             : type == "sysfs"  ? "/sys"
                             : type == "devpts" ? "/dev/pts"
                                                : "/sys/fs/selinux";
        mounts->mounts[dest] = {source, type, flags};
    } else
        return -19;
    return 0;
}

// openat2 walks components before normalizing ".." so an escape attempt
// cannot be hidden by a later component or by a link in a firmware image.
int Process::resolveOpen(int fd, u64 arg, u64 flags, u64 restrictions, std::string &path,
                         std::string &visible) {
    constexpr u64 noXdev = 1, noMagic = 2, noLinks = 4, beneath = 8, inRoot = 16, cached = 32;
    if (restrictions & ~63ull || (restrictions & (beneath | inRoot)) == (beneath | inRoot))
        return -22;
    if ((restrictions & cached) && (flags & (64 | 512)))
        return -11;
    std::string pending = stringAt(arg);
    if (pending.empty())
        return -2;
    if (pending.starts_with('/') && (restrictions & beneath))
        return -18;
    visible = "/";
    if (!pending.starts_with('/') || (restrictions & inRoot)) {
        if (fd == -100)
            visible = directories->cwd;
        else {
            auto dir = table->get(fd);
            if (!dir)
                return -9;
            if (!S_ISDIR(dir->file.mode))
                return -20;
            visible = dir->directory.empty() ? dir->file.path : dir->directory;
        }
    }
    auto root = restrictions & (beneath | inRoot) ? visible : "/";
    auto mount = [&](std::string name) {
        name = directories->absolute(name);
        while (name != "/" && !mounts->mounts.contains(name) && Scratch::parent(name) != "/")
            name = Scratch::parent(name);
        return name;
    };
    auto origin = mount(visible);
    int links = 0;
    while (!pending.empty()) {
        auto end = pending.find('/');
        auto part = pending.substr(0, end);
        pending.erase(0, end == pending.npos ? end : end + 1);
        if (part.empty() || part == ".")
            continue;
        if (part == "..") {
            if (visible != root)
                visible = Scratch::parent(visible);
            else if (restrictions & beneath)
                return -18;
            if ((restrictions & noXdev) && mount(visible) != origin)
                return -18;
            continue;
        }
        auto name = (visible == "/" ? "" : visible) + "/" + part;
        if ((restrictions & noXdev) && mount(name) != origin)
            return -18;
        auto backing = mounts->backing(directories->absolute(name));
        if ((restrictions & cached) && !scratch->nodes.contains(backing))
            return -11;
        bool last = end == pending.npos;
        File file;
        try {
            file = openFile(backing, false);
        } catch (const std::system_error &error) {
            if (!last || !(flags & 64) || error.code().value() != ENOENT)
                throw;
            visible = name;
            break;
        }
        if (S_ISLNK(file.mode) && !(last && ((flags & 0x8000) || (flags & 192) == 192))) {
            if ((restrictions & noLinks) || ++links > 40)
                return -40;
            if ((restrictions & (noMagic | beneath | inRoot)) && backing.starts_with("/proc/") &&
                (backing.find("/fd/") != backing.npos || backing.ends_with("/exe") ||
                 backing.find("/ns/") != backing.npos || backing.ends_with("/cwd") || backing.ends_with("/root")))
                return -40;
            auto bytes = file.read();
            std::string target(bytes.begin(), bytes.end());
            if (target.starts_with('/')) {
                if ((restrictions & beneath) || ((restrictions & noXdev) && mount(root) != origin))
                    return -18;
                visible = root;
            }
            pending = last ? target : target + "/" + pending;
            if (pending.size() >= 4096)
                return -36;
        } else {
            if (!last && !S_ISDIR(file.mode))
                return -20;
            visible = name;
        }
    }
    path = mounts->backing(directories->absolute(visible));
    return 0;
}
