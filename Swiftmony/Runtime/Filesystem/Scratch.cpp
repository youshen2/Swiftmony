#include "Scratch.hpp"

int Scratch::rename(const std::string &from, const std::string &to, uint32_t flags) {
    if (flags & ~1u || to.starts_with(from + "/"))
        return -22;
    auto source = nodes.find(from);
    auto dir = nodes.find(parent(to));
    if (source == nodes.end() || dir == nodes.end())
        return -2;
    if (!S_ISDIR(dir->second.mode))
        return -20;
    if (from == to)
        return 0;
    if (auto dest = nodes.find(to); dest != nodes.end()) {
        if (flags & 1)
            return -17;
        if (S_ISDIR(dest->second.mode) != S_ISDIR(source->second.mode))
            return S_ISDIR(dest->second.mode) ? -21 : -20;
        auto next = nodes.lower_bound(to + "/");
        if (next != nodes.end() && next->first.starts_with(to + "/"))
            return -39;
        nodes.erase(dest);
        sockets.erase(to);
        attributes.erase(to);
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
    move(attributes);
    return 0;
}
