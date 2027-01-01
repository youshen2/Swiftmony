#pragma once
#include "Memory.hpp"
#include <string_view>

struct Descriptor;

// Resolve SELinux userspace access-vector queries from the firmware's own CIL
// class definitions, compatibility type sets and allow rules.
struct Policy {
    struct Expression {
        enum Kind { Type, Union, Intersection, Complement, Xor, All } kind;
        u32 type = 0;
        std::vector<Expression> operands;
    };
    struct Rule {
        u32 source, target, permissions;
    };
    struct Class {
        u32 index = 0;
        std::vector<std::string> permissions;
        std::vector<Rule> rules;
        std::unordered_map<u64, u32> decisions;
    };
    std::unordered_map<std::string, u32> identifiers;
    std::unordered_map<u32, std::vector<Expression>> attributes;
    std::map<std::string, Class> classes;
    std::map<std::string, std::vector<std::string>> common;
    std::unordered_map<u64, bool> membership;
    std::shared_ptr<Storage> status;
    u32 self;
    explicit Policy(Volume &v);
    File file(const std::string &path);
    std::vector<File> list(const std::string &path);
    s64 request(Descriptor &fd, const std::string &data);
    u32 id(std::string_view name);
    u32 allowed(u32 source, u32 target, Class &cls);
    bool includes(u32 attr, u32 type);
    bool evaluate(const Expression &expression, u32 type);
    Expression expression(std::string_view &line);
    void parse(Volume &v, const std::string &path, bool rules);
};
