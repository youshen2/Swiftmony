// SPDX-License-Identifier: AGPL-3.0-only
// AArch64 Linux fanotify notification groups for guest files.
#include "../Kernel/Process.hpp"

namespace {
constexpr u32 onChild = 0x08000000, onDirectory = 0x40000000;
constexpr int reportTID = 0x100, reportFID = 0x200, reportDirectory = 0x400, reportName = 0x800;
constexpr int mountMark = 0x10, filesystemMark = 0x100;
struct Metadata {
    u32 length = 24;
    u8 version = 3, reserved = 0;
    u16 headerLength = 24;
    u64 mask;
    int fd = -1, pid;
};
static_assert(sizeof(Metadata) == 24);

// Use the same virtual inode numbers as stat() and getdents64().
void identify(Scratch &fs, File::Bytes &record, u8 type, const std::string &path, const std::string &name = {}) {
    struct Info {
        u8 type, pad;
        u16 length;
        u32 fsid[2], bytes, handleType;
    };
    auto length = (sizeof(Info) + 8 + (name.empty() ? 0 : name.size() + 1) + 3) & ~size_t(3);
    Info info{type, 0, (u16)length, {1, 0}, 8, 1};
    auto start = record.size();
    record.resize(start + length);
    auto data = record.data() + start;
    memcpy(data, &info, sizeof info);
    u64 inode = fs.number(path);
    memcpy(data + sizeof info, &inode, 8);
    if (!name.empty())
        memcpy(data + sizeof info + 8, name.c_str(), name.size() + 1);
}
} // namespace

s64 Process::markFiles(FileNotifications &stream) {
    auto x = cpu.x;
    int flags = (int)x[1], scope = flags & (mountMark | filesystemMark);
    int action = flags & 0x83;
    if ((flags & ~0x19f) || scope == (mountMark | filesystemMark))
        return -22;
    if (action == 0x80) {
        std::erase_if(stream.watches, [&](auto &item) { return item.second.id == scope; });
        return 0;
    }
    if ((action != 1 && action != 2) || !(x[2] & 0xfff) || (x[2] & ~u64(0xfff | onChild | onDirectory)))
        return -22;
    if ((x[2] & 0xfc4) && !(stream.fanFlags & (reportFID | reportDirectory)))
        return -22;
    bool follow = !(flags & 4);
    int fd = (int)x[3];
    File file;
    if (x[4])
        file = openFile(resolve(fd, x[4], follow), follow);
    else if (fd == -100)
        file = openFile(translate(directories->cwd, true));
    else if (auto handle = table->get(fd))
        file = handle->file;
    else
        return -9;
    if ((flags & 8) && !S_ISDIR(file.mode))
        return -20;
    if (action == 1) {
        auto &mark = stream.watches[file.path];
        mark.id = scope;
        mark.mask |= (u32)x[2];
    } else {
        auto it = stream.watches.find(file.path);
        if (it == stream.watches.end() || it->second.id != scope)
            return -2;
        it->second.mask &= ~(u32)x[2];
        if (!(it->second.mask & 0xfff))
            stream.watches.erase(it);
    }
    return 0;
}

bool FileNotifications::report(Process &p, const std::string &path, const std::string &parent, u32 mode,
                               u32 event) {
    if (records.size() > 4096 || (!S_ISREG(mode) && !S_ISDIR(mode)))
        return false;
    const bool dir = S_ISDIR(mode);
    u32 matched = 0;
    for (auto &[key, mark] : watches) {
        if (dir && !(mark.mask & onDirectory))
            continue;
        if (key == path) {
            u32 self = event == 0x200 ? 0x400 : event == 0x40 ? 0x800 : event;
            matched |= self & mark.mask;
        } else if ((key == parent && ((mark.mask & onChild) || (event & 0x3c0))) ||
                   (mark.id && (key == "/" || (path.starts_with(key) && path[key.size()] == '/')))) {
            matched |= event & mark.mask;
        }
    }
    if (!matched)
        return false;
    Metadata meta{};
    meta.mask = matched | (dir ? onDirectory : 0);
    meta.pid = fanFlags & reportTID ? p.tid : p.pid;
    Record record{File::Bytes(sizeof meta), {}};
    if (records.size() == 4096) {
        meta.mask = 0x4000;
        meta.pid = 0;
    } else if (fanFlags & (reportFID | reportDirectory)) {
        bool entry = matched & 0x3c0;
        if (fanFlags & reportDirectory) {
            bool withName = fanFlags & reportName;
            identify(*p.scratch, record.bytes, withName ? 2 : 3, dir && !entry ? path : parent,
                     withName ? (dir && !entry ? "." : path.substr(path.rfind('/') + 1)) : "");
        }
        if ((fanFlags & reportFID) && (!entry || !(fanFlags & reportDirectory)))
            identify(*p.scratch, record.bytes, entry ? 3 : 1, entry ? parent : path);
        meta.length = (u32)record.bytes.size();
    } else {
        // The receiver gets a read-only guest descriptor only at read(2).
        // Keep the file alive across renames and suppress recursive events.
        File file;
        try {
            file = p.openFile(path, false);
        } catch (const std::system_error &) {
            return false;
        }
        record.file = std::make_shared<Descriptor>(std::move(file), fileFlags);
        record.file->eventFile = true;
        record.file->inode = p.scratch->inode(path);
        if (record.file->inode)
            record.file->bytes = record.file->inode->data;
    }
    memcpy(record.bytes.data(), &meta, sizeof meta);
    records.push_back(std::move(record));
    activity->readable();
    return true;
}
