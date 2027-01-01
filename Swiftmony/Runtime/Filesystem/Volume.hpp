#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct File {
    std::string path;
    uint32_t mode;
    uint64_t size;
    using Bytes = std::vector<uint8_t>;
    std::function<Bytes()> read;
    std::function<Bytes(uint64_t offset, uint64_t count)> readRange;
};

struct Volume {
    explicit Volume(const std::string &directory);
    std::optional<File> find(const std::string &path, bool follow = true);
    File lookup(const std::string &path, bool follow = true);
    std::vector<File> list(const std::string &path);

  private:
    struct Partition;
    std::map<std::string, std::shared_ptr<Partition>> partitions;
};
