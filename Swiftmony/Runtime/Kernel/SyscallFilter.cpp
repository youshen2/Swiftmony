#include "Process.hpp"
#include <optional>

// The classic BPF program belongs to the guest task. It never runs on the host kernel.
namespace {
constexpr u32 allow = 0x7fff0000, logCall = 0x7ffc0000, fail = 0x50000, trap = 0x30000;
constexpr u32 killTask = 0, killGroup = 0x80000000, trace = 0x7ff00000;
constexpr u32 aarch64 = 0xc00000b7;
struct Instruction {
    u16 op;
    u8 yes, no;
    u32 value;
};
struct Arguments {
    u32 number, architecture;
    u64 pc, values[6];
};
static_assert(sizeof(Instruction) == 8 && sizeof(Arguments) == 64);
} // namespace

struct SyscallFilter {
    std::vector<Instruction> code;
    std::shared_ptr<const SyscallFilter> parent;
    size_t length = 0;
    // Each immutable filter chain belongs to one cooperative guest kernel.
    // Its syscall number and AArch64 architecture are fixed for a cache slot.
    mutable std::array<std::optional<u32>, 512> decisions{};

    bool valid() const {
        if (code.empty() || (code.back().op & 7) != 6)
            return false;
        for (size_t i = 0; i < code.size(); ++i) {
            auto [op, t, f, k] = code[i];
            switch (op) {
            case 0x20:
                if ((k & 3) || k > sizeof(Arguments) - 4)
                    return false;
                break;
            case 0x60:
            case 0x61:
            case 2:
            case 3:
                if (k >= 16)
                    return false;
                break;
            case 0x00:
            case 0x01:
            case 0x80:
            case 0x81:
            case 0x07:
            case 0x87:
            case 0x06:
            case 0x16:
                break;
            case 0x05:
                if (k >= code.size() - i - 1)
                    return false;
                break;
            case 0x15:
            case 0x1d:
            case 0x25:
            case 0x2d:
            case 0x35:
            case 0x3d:
            case 0x45:
            case 0x4d:
                if (i + 1 + std::max(t, f) >= code.size())
                    return false;
                break;
            default:
                if ((op & 7) != 4 || op > 0xac || op == 0x8c)
                    return false;
                if ((op == 0x34 || op == 0x94) && !k)
                    return false;
                if ((op == 0x64 || op == 0x74) && k > 31)
                    return false;
            }
        }
        return true;
    }

    u32 evaluate(const Arguments &args, bool &fixed) const {
        u32 a = 0, x = 0, m[16]{};
        for (size_t pc = 0; pc < code.size(); ++pc) {
            auto [op, t, f, k] = code[pc];
            u32 v = op & 8 ? x : k;
            switch (op & 7) {
            case 0:
                if (op == 0x20) {
                    if (k >= offsetof(Arguments, pc))
                        fixed = false;
                    memcpy(&a, reinterpret_cast<const u8 *>(&args) + k, 4);
                } else
                    a = op == 0x80 ? sizeof args : op == 0x60 ? m[k] : k;
                break;
            case 1:
                x = op == 0x81 ? sizeof args : op == 0x61 ? m[k] : k;
                break;
            case 2:
                m[k] = a;
                break;
            case 3:
                m[k] = x;
                break;
            case 4:
                switch (op >> 4) {
                case 0:
                    a += v;
                    break;
                case 1:
                    a -= v;
                    break;
                case 2:
                    a *= v;
                    break;
                case 3:
                    if (!v)
                        return 0;
                    a /= v;
                    break;
                case 4:
                    a |= v;
                    break;
                case 5:
                    a &= v;
                    break;
                case 6:
                    a <<= (v & 31);
                    break;
                case 7:
                    a >>= (v & 31);
                    break;
                case 8:
                    a = 0u - a;
                    break;
                case 9:
                    if (!v)
                        return 0;
                    a %= v;
                    break;
                case 10:
                    a ^= v;
                    break;
                }
                break;
            case 5:
                if (op == 5)
                    pc += k;
                else {
                    auto cmp = op >> 4;
                    bool pass = cmp == 1 ? a == v : cmp == 2 ? a > v : cmp == 3 ? a >= v : bool(a & v);
                    pc += pass ? t : f;
                }
                break;
            case 6:
                return op == 0x16 ? a : k;
            case 7:
                if (op == 7)
                    x = a;
                else
                    a = x;
                break;
            }
        }
        return killGroup;
    }

    u32 decide(const CPU &cpu) const {
        u32 nr = (u32)cpu.x[8];
        if (nr < decisions.size() && decisions[nr])
            return *decisions[nr];
        Arguments args{nr, aarch64, cpu.pc};
        memcpy(args.values, cpu.x, sizeof args.values);
        bool fixed = true;
        u32 result = allow;
        for (auto *f = this; f; f = f->parent.get()) {
            auto r = f->evaluate(args, fixed);
            if (int32_t(r & 0xffff0000) < int32_t(result & 0xffff0000))
                result = r;
        }
        // A PC or argument read anywhere on this path makes it dynamic.
        // Only the decision is cached. Its effects run on every invocation.
        if (fixed && nr < decisions.size())
            decisions[nr] = result;
        return result;
    }
};

s64 Process::configureFilter(u64 operation, u64 flags, u64 arg) {
    if (operation == 2 && !flags) {
        switch (get<u32>(arg)) {
        case allow:
        case logCall:
        case fail:
        case trap:
        case killTask:
        case killGroup:
        case trace:
            return 0;
        default:
            return -95;
        }
    }
    if (operation != 1 || (flags & ~7ull))
        return -22;
    if (!noNewPrivileges && !(capabilities[0] & (1u << 21)))
        return -13;
    auto size = get<u16>(arg);
    if (!size || size > 4096)
        return -22;
    auto program = std::make_shared<SyscallFilter>();
    program->parent = filter;
    program->length = size + (filter ? filter->length + 4 : 0);
    if (program->length > 32768)
        return -12;
    program->code.resize(size);
    if (!transfer(get<u64>(arg + 8), program->code.data(), size * sizeof(Instruction), false, Read))
        return -14;
    if (!program->valid())
        return -22;
    if (flags & 1) {
        for (auto &[id, t] : kernel->tasks) {
            if (t->pid != pid || !t->filter)
                continue;
            auto f = filter;
            while (f && f != t->filter)
                f = f->parent;
            if (!f)
                return id;
        }
        for (auto &[_, t] : kernel->tasks) {
            if (t->pid != pid)
                continue;
            t->filter = program;
            t->noNewPrivileges |= noNewPrivileges;
        }
    } else
        filter = program;
    return 0;
}

s64 Process::filteredCall() {
    u32 result = filter->decide(cpu);
    if (result == allow)
        return syscall();
    auto action = result & 0xffff0000;
    if (action == logCall) {
        log("[seccomp] " + program + " syscall " + std::to_string((u32)cpu.x[8]) + "\n");
        return syscall();
    }
    if (action == fail)
        return -std::min<int>(4095, result & 0xffff);
    if (action == trace)
        return -38;
    if (action == trap && !(blocked & (1ull << 30)) && (*group->actions)[31].handler > 1) {
        trapData = result & 0xffff;
        kernel->signal(tid, 31, true);
        return -38;
    }
    log("[seccomp] " + program + " syscall " + std::to_string((u32)cpu.x[8]) + " SIGSYS\n");
    terminate(31, action != killTask);
    return 0;
}
