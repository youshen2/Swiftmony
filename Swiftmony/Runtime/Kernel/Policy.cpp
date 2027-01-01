#include "Policy.hpp"
#include "Handles.hpp"
#include <charconv>
#include <sstream>

namespace {
using View = std::string_view;
View word(View &text) {
    auto start = text.find_first_not_of("() \t\r");
    if (start == text.npos) {
        text = {};
        return {};
    }
    text.remove_prefix(start);
    auto name = text.substr(0, text.find_first_of("() \t\r"));
    text.remove_prefix(name.size());
    return name;
}
std::vector<std::string> names(View line) {
    std::vector<std::string> items;
    while (!line.empty()) {
        auto value = word(line);
        if (!value.empty())
            items.emplace_back(value);
    }
    return items;
}
View typeName(View label) {
    for (int i = 0; i < 2; ++i) {
        auto at = label.find(':');
        if (at == label.npos)
            return {};
        label.remove_prefix(at + 1);
    }
    return label.substr(0, label.find(':'));
}
constexpr View root = "/sys/fs/selinux";
constexpr View classRoot = "/sys/fs/selinux/class/";
[[noreturn]] void missing() { throw std::system_error(ENOENT, std::generic_category()); }
} // namespace

Policy::Policy(Volume &v) {
    self = id("self");
    std::string version;
    try {
        auto raw = v.lookup("/vendor/etc/selinux/version").read();
        for (auto ch : raw)
            if (ch >= '0' && ch <= '9')
                version.push_back((char)ch);
    } catch (const std::system_error &) {
    }
    std::vector<std::string> paths = {"/system/etc/selinux/system_common.cil",
                                      "/system/etc/selinux/system.cil",
                                      "/system/etc/selinux/compatible/" + version + ".cil",
                                      "/vendor/etc/selinux/public_common.cil",
                                      "/vendor/etc/selinux/public.cil",
                                      "/vendor/etc/selinux/vendor_common.cil",
                                      "/vendor/etc/selinux/vendor.cil"};
    for (bool rules : {false, true})
        for (auto &path : paths)
            parse(v, path, rules);
    status = std::make_shared<Storage>(File::Bytes(pageSize));
    const u32 state[] = {1, 0, 1, 1, 1};
    memcpy(status->bytes.data(), state, sizeof state);
}

u32 Policy::id(View name) {
    return identifiers.try_emplace(std::string(name), (u32)identifiers.size() + 1).first->second;
}

Policy::Expression Policy::expression(View &line) {
    auto skipSpace = [&] {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
    };
    skipSpace();
    if (!line.starts_with("("))
        return {Expression::Type, id(word(line))};
    line.remove_prefix(1);
    skipSpace();
    Expression item{Expression::Union};
    if (line.starts_with("and ")) {
        item.kind = Expression::Intersection;
        word(line);
    } else if (line.starts_with("not ")) {
        item.kind = Expression::Complement;
        word(line);
    } else if (line.starts_with("or "))
        word(line);
    else if (line.starts_with("xor ")) {
        item.kind = Expression::Xor;
        word(line);
    } else if (line.starts_with("all)")) {
        item.kind = Expression::All;
        word(line);
    }
    while (!line.empty()) {
        skipSpace();
        if (line.starts_with(")")) {
            line.remove_prefix(1);
            break;
        }
        if (!line.empty())
            item.operands.push_back(expression(line));
    }
    return item;
}

void Policy::parse(Volume &v, const std::string &path, bool rules) {
    File::Bytes bytes;
    try {
        bytes = v.lookup(path).read();
    } catch (const std::system_error &) {
        return;
    }
    View data((const char *)bytes.data(), bytes.size());
    while (!data.empty()) {
        auto line = data.substr(0, data.find('\n'));
        data.remove_prefix(std::min(data.size(), line.size() + 1));
        if (line.size() < 3 || line.front() != '(')
            continue;
        auto op = word(line);
        if (rules) {
            if (op != "allow")
                continue;
            auto a = id(word(line)), b = id(word(line));
            auto it = classes.find(std::string(word(line)));
            if (it == classes.end())
                continue;
            auto &cls = it->second;
            u32 flags = 0;
            while (!line.empty()) {
                auto perm = word(line);
                auto pos = std::find(cls.permissions.begin(), cls.permissions.end(), perm);
                if (pos != cls.permissions.end() && pos - cls.permissions.begin() < 32)
                    flags |= 1u << (pos - cls.permissions.begin());
            }
            cls.rules.push_back({a, b, flags});
        } else if (op == "class" || op == "common") {
            std::string name(word(line));
            (op == "class" ? classes[name].permissions : common[name]) = names(line);
        } else if (op == "classcommon") {
            auto &perms = classes[std::string(word(line))].permissions;
            auto &prefix = common[std::string(word(line))];
            perms.insert(perms.begin(), prefix.begin(), prefix.end());
        } else if (op == "classorder") {
            u32 index = 1;
            for (auto &name : names(line))
                classes[name].index = index++;
        } else if (op == "typeattributeset") {
            auto name = id(word(line));
            attributes[name].push_back(expression(line));
        }
    }
}

bool Policy::evaluate(const Expression &expr, u32 type) {
    auto match = [&](auto &child) { return evaluate(child, type); };
    auto &args = expr.operands;
    switch (expr.kind) {
    case Expression::Type:
        return includes(expr.type, type);
    case Expression::Union:
        return std::any_of(args.begin(), args.end(), match);
    case Expression::Intersection:
        return std::all_of(args.begin(), args.end(), match);
    case Expression::Complement:
        return std::none_of(args.begin(), args.end(), match);
    case Expression::Xor:
        return std::count_if(args.begin(), args.end(), match) & 1;
    case Expression::All:
        return true;
    }
}

bool Policy::includes(u32 attr, u32 type) {
    if (attr == type)
        return true;
    auto set = attributes.find(attr);
    if (set == attributes.end())
        return false;
    u64 key = ((u64)attr << 32) | type;
    auto [it, inserted] = membership.emplace(key, false);
    if (!inserted)
        return it->second;
    bool value =
        std::any_of(set->second.begin(), set->second.end(), [&](auto &expr) { return evaluate(expr, type); });
    membership[key] = value;
    return value;
}

u32 Policy::allowed(u32 source, u32 target, Class &cls) {
    auto [it, inserted] = cls.decisions.emplace(((u64)source << 32) | target, 0);
    if (inserted) {
        for (auto &r : cls.rules)
            if (includes(r.source, source) &&
                (r.target == self ? source == target : includes(r.target, target)))
                it->second |= r.permissions;
    }
    return it->second;
}

File Policy::file(const std::string &path) {
    auto text = [&](const std::string &data, u32 mode = S_IFREG | 0444) {
        return File{path, mode, data.size(), [data] { return File::Bytes(data.begin(), data.end()); }};
    };
    if (path == root || path == "/sys/fs/selinux/class")
        return text("", S_IFDIR | 0555);
    auto name = View(path).substr(root.size() + 1);
    if (name == "enforce" || name == "deny_unknown" || name == "mls")
        return text("1");
    if (name == "checkreqprot")
        return text("0");
    if (name == "policyvers")
        return text("31");
    if (name == "status")
        return {path, S_IFREG | 0444, pageSize, [data = status] { return data->read(); }};
    if (name == "load")
        return text("", S_IFREG | 0600);
    if (name == "access" || name == "context")
        return text("", S_IFREG | 0666);
    if (!path.starts_with(classRoot))
        missing();
    auto cls = View(path).substr(classRoot.size());
    auto slash = cls.find('/');
    auto it = classes.find(std::string(cls.substr(0, slash)));
    if (it == classes.end())
        missing();
    if (slash == cls.npos)
        return text("", S_IFDIR | 0555);
    auto end = cls.substr(slash + 1);
    if (end == "index")
        return text(std::to_string(it->second.index));
    if (end == "perms")
        return text("", S_IFDIR | 0555);
    if (end.starts_with("perms/")) {
        auto &perms = it->second.permissions;
        auto match = std::find(perms.begin(), perms.end(), end.substr(6));
        if (match != perms.end())
            return text(std::to_string(match - perms.begin() + 1));
    }
    missing();
}

std::vector<File> Policy::list(const std::string &path) {
    std::vector<File> files;
    auto add = [&](const auto &name) { files.push_back(file(path + "/" + name)); };
    if (path == root) {
        for (auto entry :
             {"class", "enforce", "deny_unknown", "mls", "status", "policyvers", "access", "context"})
            add(entry);
    } else if (path == "/sys/fs/selinux/class") {
        for (auto &[name, _] : classes)
            add(name);
    } else if (path.ends_with("/perms")) {
        auto name = path.substr(classRoot.size(), path.size() - classRoot.size() - 6);
        for (auto &perm : classes.at(name).permissions)
            add(perm);
    } else {
        add("index");
        add("perms");
    }
    return files;
}

s64 Policy::request(Descriptor &fd, const std::string &data) {
    std::string response;
    if (fd.file.path.ends_with("/access")) {
        std::istringstream query(data);
        std::string source, target;
        u32 cls, requested;
        if (!(query >> source >> target >> cls >> std::hex >> requested))
            return -22;
        auto rule = std::find_if(classes.begin(), classes.end(),
                                 [&](auto &entry) { return entry.second.index == cls; });
        if (rule == classes.end())
            return -22;
        auto bits = allowed(id(typeName(source)), id(typeName(target)), rule->second);
        std::ostringstream reply;
        reply << std::hex << bits << " ffffffff 0 ffffffff 1 0";
        response = reply.str();
    } else if (fd.file.path.ends_with("/context")) {
        auto name = typeName(data);
        if (!identifiers.contains(std::string(name)))
            return -22;
        response = data;
    } else
        return -13;
    fd.bytes = std::make_shared<Storage>(File::Bytes(response.begin(), response.end()));
    fd.offset = 0;
    return data.size();
}
