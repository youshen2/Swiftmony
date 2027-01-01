#include "Scratch.hpp"

namespace {
std::string_view volume(std::string_view path) {
    auto first = path.find('/', 1);
    return path.substr(0, path.starts_with("@mnt/") ? path.find('/', first + 1) : first);
}
} // namespace

int Scratch::link(const std::string &from, const std::string &to, const std::shared_ptr<Entry> &entry) {
    if (volume(from) != volume(to))
        return -18;
    auto dir = inode(parent(to));
    if (!dir)
        return -2;
    if (!S_ISDIR(dir->mode))
        return -20;
    if (dir->inheritProject && dir->project != entry->project)
        return -18;
    if (nodes.size() >= 65536)
        return -28;
    if (!nodes.emplace(to, entry).second)
        return -17;
    ++entry->links;
    return 0;
}

int Scratch::rename(const std::string &from, const std::string &to, uint32_t flags) {
    if (flags & ~1u || to.starts_with(from + "/"))
        return -22;
    if (volume(from) != volume(to))
        return -18;
    auto source = nodes.find(from);
    auto dir = nodes.find(parent(to));
    if (source == nodes.end() || dir == nodes.end())
        return -2;
    if (!S_ISDIR(dir->second->mode))
        return -20;
    if (dir->second->inheritProject && dir->second->project != source->second->project)
        return -18;
    if (auto dest = nodes.find(to); dest != nodes.end()) {
        if (flags & 1)
            return -17;
        if (S_ISDIR(dest->second->mode) != S_ISDIR(source->second->mode))
            return S_ISDIR(dest->second->mode) ? -21 : -20;
        auto next = nodes.lower_bound(to + "/");
        if (next != nodes.end() && next->first.starts_with(to + "/"))
            return -39;
        if (source->second == dest->second)
            return 0;
        --dest->second->links;
        nodes.erase(dest);
        sockets.erase(to);
    }
    auto move = [&](auto &map) {
        auto replace = [&](auto it) {
            auto item = map.extract(it);
            item.key().replace(0, from.size(), to);
            map.insert(std::move(item));
        };
        if (auto it = map.find(from); it != map.end())
            replace(it);
        auto it = map.lower_bound(from + "/");
        while (it != map.end() && it->first.starts_with(from + "/"))
            replace(it++);
    };
    move(nodes);
    move(sockets);
    return 0;
}
