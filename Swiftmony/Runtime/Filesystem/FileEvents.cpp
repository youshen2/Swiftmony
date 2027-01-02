#include "../Kernel/Process.hpp"

void FileNotifications::enqueue(int id, u32 mask, u32 cookie, const std::string &name) {
    if (records.size() > 4096)
        return;
    if (records.size() == 4096) {
        id = -1;
        mask = 0x4000;
    }
    u32 size = name.empty() || id == -1 ? 0 : (u32)(name.size() + 16) & ~15u;
    u32 header[] = {(u32)id, mask, cookie, size};
    File::Bytes record(16 + size);
    memcpy(record.data(), header, sizeof header);
    if (size)
        memcpy(record.data() + 16, name.c_str(), name.size() + 1);
    if (records.empty() || records.back().bytes != record) {
        records.push_back({std::move(record), {}});
        activity->readable();
    }
}

void Process::notify(const std::string &path, u32 mode, u32 event, u32 cookie) {
    auto &watchers = kernel->watchers;
    if (watchers.empty() || path.empty())
        return;
    auto parent = Scratch::parent(path);
    std::erase_if(watchers, [&](auto &weak) {
        auto stream = weak.lock();
        if (!stream)
            return true;
        if (stream->fanFlags >= 0) {
            if (stream->report(*this, path, parent, mode, event))
                ++kernel->revision;
            return false;
        }
        auto emit = [&](const std::string &key, u32 bits, bool child) {
            auto it = stream->watches.find(key);
            if (it == stream->watches.end())
                return;
            auto [id, mask] = it->second;
            bool matched = mask & bits;
            if (matched) {
                if (S_ISDIR(mode))
                    bits |= 0x40000000;
                stream->enqueue(id, bits, cookie, child ? path.substr(path.rfind('/') + 1) : "");
                ++kernel->revision;
            }
            if ((!child && event == 0x200) || (matched && (mask & 0x80000000))) {
                stream->enqueue(id, 0x8000);
                stream->watches.erase(it);
                ++kernel->revision;
            }
        };
        if (path != parent)
            emit(parent, event, true);
        if (event != 0x100 && event != 0x80)
            emit(path, event == 0x200 ? 0x400 : event == 0x40 ? 0x800 : event, false);
        return false;
    });
}

s64 Process::notificationCall() {
    auto x = cpu.x;
    if (x[8] == 26 || x[8] == 262) {
        bool fan = x[8] == 262;
        if (fan && !(capabilities[0] & (1u << 21)))
            return -1;
        if (fan && ((x[0] & ~0xf33ull) || ((x[0] & 0x800) && !(x[0] & 0x400)) || (x[1] & 3)))
            return -22;
        if (!fan && (x[0] & ~0x80800ull))
            return -22;
        auto flags = fan ? ((x[0] & 1 ? 0x80000 : 0) | (x[0] & 2 ? 0x800 : 0)) : (int)x[0];
        auto h = std::make_shared<Descriptor>(File{fan ? "fanotify" : "inotify", S_IFREG | 0400, 0, {}}, flags);
        h->notifications = std::make_shared<FileNotifications>();
        if (fan) {
            h->notifications->fanFlags = (int)x[0];
            h->notifications->fileFlags = (int)x[1];
        }
        kernel->watchers.emplace_back(h->notifications);
        return addFile(h, flags);
    }
    auto h = table->get((int)x[0]);
    if (!h)
        return -9;
    if (!h->notifications)
        return -22;
    auto &stream = *h->notifications;
    if (x[8] == 263)
        return stream.fanFlags >= 0 ? markFiles(stream) : -22;
    if (stream.fanFlags >= 0 && (x[8] == 27 || x[8] == 28))
        return -22;
    if (x[8] == 27) {
        u32 mask = (u32)x[2];
        if (!(mask & 0xfff))
            return -22;
        bool follow = !(mask & 0x2000000);
        auto file = openFile(resolve(-100, x[1], follow), follow);
        if ((mask & 0x1000000) && !S_ISDIR(file.mode))
            return -20;
        auto &sub = stream.watches[file.path];
        if (!sub.id)
            sub.id = stream.next++;
        else if (mask & 0x10000000)
            return -17;
        sub.mask = (mask & 0x20000000) ? sub.mask | mask : mask;
        return sub.id;
    }
    if (x[8] == 28) {
        auto it = std::find_if(stream.watches.begin(), stream.watches.end(),
                               [&](auto &item) { return item.second.id == (int)x[1]; });
        if (it == stream.watches.end())
            return -22;
        stream.enqueue(it->second.id, 0x8000);
        stream.watches.erase(it);
        ++kernel->revision;
        return 0;
    }
    if (x[8] == 29) {
        if (x[1] != 0x541b)
            return -25;
        u32 size = 0;
        for (auto &record : stream.records)
            size += record.bytes.size();
        put(x[2], &size, 4);
        return 0;
    }
    if (stream.records.empty())
        return (h->flags & 0x800) ? -11 : suspend(Wait::IO);
    u64 used = 0;
    while (!stream.records.empty()) {
        auto &record = stream.records.front();
        if (record.bytes.size() > x[2] - used)
            break;
        int fd = -1;
        if (record.file) {
            fd = addFile(record.file, stream.fileFlags);
            if (fd < 0)
                return used ? (s64)used : fd;
            memcpy(record.bytes.data() + 16, &fd, 4);
        }
        if (!transfer(x[1] + used, record.bytes.data(), record.bytes.size(), true, Write)) {
            if (fd >= 0)
                table->close(fd);
            return used ? (s64)used : -14;
        }
        used += record.bytes.size();
        stream.records.pop_front();
    }
    return used ? (s64)used : -22;
}

s64 Process::copyFile() {
    auto x = cpu.x;
    bool range = x[8] == 285;
    auto source = table->get((int)x[range ? 0 : 1]), dest = table->get((int)x[range ? 2 : 0]);
    if (!source || !dest || !dest->writable() || (source->flags & 3) == 1)
        return -9;
    if (!S_ISREG(source->file.mode) || !S_ISREG(dest->file.mode) || (dest->flags & 1024))
        return -22;
    if (range && x[5])
        return -22;
    auto in = contents(*source), out = dest->bytes;
    auto sourceOffset = x[range ? 1 : 2], destOffset = range ? x[3] : 0;
    auto from = sourceOffset ? get<u64>(sourceOffset) : source->offset;
    auto to = destOffset ? get<u64>(destOffset) : dest->offset;
    if ((s64)from < 0 || (s64)to < 0)
        return -22;
    if (from >= in->length)
        return 0;
    auto length = std::min({x[range ? 4 : 3], in->length - from, u64(4 << 20)});
    if (!length)
        return 0;
    if (in == out && from < to + length && to < from + length)
        return -22;
    if ((out->seals & 24) || ((out->seals & 4) && to + length > out->length))
        return -1;
    if (to + length > out->length && !out->resize(to + length))
        return -28;
    memcpy(out->bytes.data() + to, in->bytes.data() + from, length);
    from += length;
    to += length;
    if (sourceOffset)
        put(sourceOffset, &from, 8);
    else
        source->offset = from;
    if (destOffset)
        put(destOffset, &to, 8);
    else
        dest->offset = to;
    notify(source->file.path, source->file.mode, 1);
    notify(dest->file.path, dest->file.mode, 2);
    return length;
}
