#pragma once
#include <cstdint>
#include <string>

struct Process;

struct SystemData {
    std::string path;
    const uint8_t *key;
    bool installed = false;
    void restore(Process &root);
    void save(Process &root);
};
