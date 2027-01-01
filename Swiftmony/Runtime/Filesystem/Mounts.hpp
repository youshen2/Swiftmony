#pragma once
#include <map>
#include <memory>
#include <string>

struct UTSNamespace {
    static constexpr uint64_t flag = 0x04000000;
    unsigned id = 1;
    std::string hostname = "swiftmony", domain;
};

// Both names in a binding belong to the guest. A backing path identifies either
// an image inode or an entry in Scratch. It is never a path in the iOS sandbox.
struct MountNamespace {
    struct Mount {
        std::string backing, type;
        uint64_t flags;
    };
    unsigned id = 1;
    std::string root;
    std::map<std::string, Mount> mounts;
    std::string backing(const std::string &name) const;
    std::string describe(const std::string &root) const;
};
struct Directories {
    std::string root, cwd = "/";
    bool detachedRoot = false;
    std::string absolute(const std::string &path) const {
        return !root.empty() && path == "/" ? root : root + path;
    }
};
