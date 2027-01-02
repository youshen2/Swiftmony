#include "Process.hpp"
#include "../Network/Ethernet.hpp"
#include "../Devices/Display.hpp"
#include "../Filesystem/SystemData.hpp"
#include <cfenv>
#include <cstdlib>
#include <iomanip>

namespace {
struct ELF {
    u8 ident[16];
    u16 type, machine;
    u32 version;
    u64 entry, phoff, shoff;
    u32 flags;
    u16 ehsize, phsize, phnum, shsize, shnum, shstr;
};
struct Segment {
    u32 type, flags;
    u64 offset, va, pa, fileSize, size, align;
};
struct Loaded {
    u64 entry, phdr;
    u16 count;
    std::string interpreter;
};
static_assert(sizeof(ELF) == 64 && sizeof(Segment) == 56);

Loaded loadELF(Process &p, const std::string &path, u64 base) {
    auto file = p.openFile(path);
    if ((file.mode & 0170000) != 0100000)
        throw std::runtime_error("请选择普通 ELF 文件");
    auto storage = p.scratch->contents(file);
    const auto &bytes = storage->bytes;
    ELF elf{};
    if (storage->length >= sizeof elf)
        memcpy(&elf, bytes.data(0, sizeof elf), sizeof elf);
    if (memcmp(elf.ident, "\177ELF\2\1", 6) || elf.machine != 183 || (elf.type != 2 && elf.type != 3) ||
        elf.phsize != sizeof(Segment) || elf.phoff > storage->length || !elf.phnum || elf.phnum > 1024 ||
        elf.phnum * sizeof(Segment) > storage->length - elf.phoff)
        throw std::runtime_error(path + " 不是受支持的 AArch64 ELF 程序");
    if (elf.type == 2)
        base = 0;
    Loaded info{base + elf.entry, 0, elf.phnum, {}};
    for (unsigned i = 0; i < elf.phnum; ++i) {
        Segment s;
        memcpy(&s, bytes.data(elf.phoff + i * sizeof s, sizeof s), sizeof s);
        if (s.type != 1 && s.type != 3)
            continue;
        if (s.offset > storage->length || s.fileSize > storage->length - s.offset)
            throw std::runtime_error("ELF 段被截断");
        if (s.type == 3) {
            if (!s.fileSize || s.fileSize > 4096)
                throw std::runtime_error("PT_INTERP 损坏");
            auto start = bytes.data(s.offset, s.fileSize);
            if (start[s.fileSize - 1])
                throw std::runtime_error("PT_INTERP 损坏");
            info.interpreter = (const char *)start;
            continue;
        }
        if (s.fileSize > s.size || s.va >= lastAddress)
            throw std::runtime_error("PT_LOAD 损坏");
        if (!s.size)
            continue;
        u64 at = base + s.va;
        // File-backed segments include the bytes before p_offset on their first page.
        u64 prefix = std::min(s.offset, at % pageSize);
        int prot = ((s.flags & 4) >> 2) | (s.flags & 2) | ((s.flags & 1) << 2);
        if (at < pageSize || at >= lastAddress || s.size > lastAddress - at || s.fileSize > s.size ||
            (s.offset - prefix) % pageSize)
            throw std::runtime_error("ELF 段地址无效");
        u64 end = at + s.fileSize;
        if (s.fileSize) {
            p.vm->install(down(at), {up(end), prot, false, storage, s.offset - prefix, file.path});
            if (s.size > s.fileSize && end % pageSize) {
                p.vm->protect(down(end), up(end), prot | Write);
                auto tail = p.pointer(end, Write);
                if (!tail)
                    throw std::runtime_error("ELF 段被截断");
                memset(tail, 0, up(end) - end);
                p.vm->protect(down(end), up(end), prot);
            }
        }
        auto startBss = s.fileSize ? up(end) : down(at);
        if (startBss < at + s.size)
            p.map(startBss, at + s.size - startBss, prot);
        if (elf.phoff >= s.offset && elf.phoff < s.offset + s.fileSize)
            info.phdr = at + (elf.phoff - s.offset);
    }
    if (!p.pointer(info.entry, Execute))
        throw std::runtime_error("无效的 ELF 入口地址");
    return info;
}

std::vector<std::string> split(const std::string &s) {
    std::vector<std::string> result;
    std::string word;
    char quote = 0;
    bool escape = false, have = false;
    for (char ch : s) {
        if (escape) {
            word += ch;
            escape = false;
        } else if (ch == '\\' && quote != '\'')
            escape = true;
        else if (quote) {
            if (ch == quote)
                quote = 0;
            else
                word += ch;
        } else if (ch == '"' || ch == '\'')
            quote = ch;
        else if (ch == ' ' || ch == '\t') {
            if (have) {
                result.push_back(word);
                word.clear();
                have = false;
            }
            continue;
        } else
            word += ch;
        have = true;
    }
    if (quote || escape)
        throw std::runtime_error("请补全参数中的引号或转义字符");
    if (have)
        result.push_back(word);
    return result;
}
} // namespace

Process::Process(const char *directory, const char *model, const char *serial, SMProgress keepGoing,
                 SMLog output)
    : volume(directory), model(model), serial(serial), output(output), running(keepGoing) {
    group->limits[3].current = 8 << 20;
    group->limits[7] = {DescriptorTable::limit, DescriptorTable::limit};
    group->limits[13] = group->limits[14] = {0, 0}; // nice and realtime priority
    cpu.m = this;
    cpu.cntfrq = 1000000000;
    sysreg_init(&cpu);
    for (int i = 0; i < 3; ++i)
        addFile(std::make_shared<Descriptor>(File{"/dev/console", S_IFCHR | 0666, 0, {}}, i ? 1 : 0));
}

void Process::load(const std::string &path, const std::string &arguments) {
    scratch->systemBoot = path == "/system/bin/init";
    auto args = split(arguments);
    args.insert(args.begin(), path == "/system/bin/init" ? "/bin/init" : path);
    startImage(
        path, args,
        {"PATH=/system/bin:/bin:/vendor/bin", "HOME=/data/local/tmp", "TERM=xterm-256color", "LANG=C.UTF-8"},
        true);
}
void Process::startImage(const std::string &path, const std::vector<std::string> &argv,
                         const std::vector<std::string> &environment, bool announce) {
    program = path;
    threadName = path.substr(path.find_last_of('/') + 1).substr(0, 15);
    group->name = threadName;
    auto main = loadELF(*this, program, 0x40000000);
    u64 loaderBase = 0;
    cpu.pc = main.entry;
    if (!main.interpreter.empty()) {
        loaderBase = 0x100000000;
        cpu.pc = loadELF(*this, main.interpreter, loaderBase).entry;
    }
    constexpr u64 top = 0x7fffff0000;
    map(top - (8 << 20), 8 << 20, Read | Write);
    u64 sp = top;
    auto push = [&](const std::string &s) {
        sp -= s.size() + 1;
        put(sp, s.c_str(), s.size() + 1);
        return sp;
    };
    // Linux exposes a contiguous argv area. Services rename themselves in this space.
    u64 execName = push(path);
    envEnd = sp;
    std::vector<u64> stack(argv.size() + environment.size() + 3);
    stack[0] = argv.size();
    for (size_t n = environment.size(); n; --n)
        stack[argv.size() + 1 + n] = push(environment[n - 1]);
    envStart = sp;
    for (size_t n = argv.size(); n; --n)
        stack[n] = push(argv[n - 1]);
    argvStart = sp;
    u8 random[16];
    arc4random_buf(random, sizeof random);
    sp -= sizeof random;
    put(sp, random, sizeof random);
    u64 randomAddress = sp;
    u64 platform = push("aarch64");
    u64 aux[] = {3,  main.phdr,  4,  sizeof(Segment),
                 5,  main.count, 6,  pageSize,
                 7,  loaderBase, 8,  0,
                 9,  main.entry, 11, (u64)uid,
                 12, (u64)uid,   13, (u64)gid,
                 14, (u64)gid,   15, platform,
                 16, 0x1fb,      17, 100,
                 23, 0,          25, randomAddress,
                 26, 0,          31, execName,
                 0,  0};
    stack.insert(stack.end(), std::begin(aux), std::end(aux));
    cpu.sp_el[0] = (sp - stack.size() * 8) & ~15ull;
    put(cpu.sp_el[0], stack.data(), stack.size() * 8);
    if (!announce)
        return;
    std::ostringstream line;
    line << "ELF · " << path << "  0x" << std::hex << main.entry << "\n";
    if (loaderBase)
        line << "加载器 · " << main.interpreter << "  0x" << cpu.pc << "\n";
    log(line.str() + "\n");
}

void Process::log(const std::string &s) {
    if (kernel && kernel->device &&
        ((pid == 1 && s.find("bootevent.") != std::string::npos) ||
         (program == "/system/bin/samgr" && s.find("SAMGR:") != std::string::npos)))
        kernel->device->bootEvent(s);
    if (s.empty() || s.starts_with("HiLogBase:") || s.starts_with("HiLogAdapter_init"))
        return;
    if (kernel->streaming) {
        output(s.c_str());
        return;
    }
    if (kernel->logged >= 262144)
        return;
    kernel->logged += s.size();
    output(s.c_str());
    if (kernel->logged >= 262144)
        output("\n已达到日志长度上限。\n");
}

void Process::runSlice(bool interactive) {
    u32 insn = 0;
    yieldReason = Yield::None;
    fpcr_host_sync(cpu.fpcr);
    fpsr_clear();
    u64 limit = cpu.icount + quantum(interactive);
    bool foreground = interactive && rendering();
    while (!exited && wait == Wait::None && cpu.icount < limit && yieldReason == Yield::None) {
        if (interrupted && cpu.pc == signalReturnPC) {
            auto count = cpu.icount;
            cpu = *interrupted;
            cpu.icount = count;
            cpu.m = this;
            blocked = savedMask;
            fpcr_host_sync(cpu.fpcr);
            fpsr_clear();
            interrupted.reset();
            deliverSignal();
        }
        cpu.cur_insn_pc = cpu.pc;
        auto base = down(cpu.pc);
        auto code = pointer(base, Execute);
        if (code && !(cpu.pc & 3)) {
            // Shared writable files can change their backing address on a store.
            const auto &slot = vm->cache[vm->index(base)];
            if (slot.imagePage && !cpu.fpcr && kernel->nativeBlocks.enabled()) {
                insn = kernel->nativeBlocks.run(cpu, kernel->decoded.get(), code, slot.imagePage, limit,
                                                foreground);
            } else if (slot.stableCode()) {
                insn = pd_run(&cpu, kernel->decoded.get(), code, &exception, limit, vm->dtlb(), nullptr,
                              !kernel->nativeBlocks.enabled());
            } else {
                memcpy(&insn, code + (cpu.pc - base), 4);
                cpu.pc += 4;
                exec_a64(&cpu, insn);
                ++cpu.icount;
            }
            if (!exception)
                continue;
            if (exception == EC_SVC64 + 1) {
                exception = 0;
                // A syscall can clone the CPU or snapshot it for a signal.
                fpsr_sync(&cpu);
                dispatch();
                fpsr_clear();
                if ((pending || group->pending) && wait == Wait::None && !exited)
                    deliverSignal();
                continue;
            }
        } else {
            exception = EC_IABORT_LOWER + 1;
            faultAddress = cpu.pc;
        }
        std::ostringstream error;
        error << "ARM64 异常  EC=0x" << std::hex << exception - 1 << "  PC=0x" << cpu.cur_insn_pc
              << "  指令=0x" << insn << "  地址=0x" << faultAddress << "  LR=0x" << cpu.x[30];
        auto it = vm->regions.upper_bound(cpu.cur_insn_pc);
        if (it != vm->regions.begin()) {
            --it;
            error << "\n" << it->second.path << " + 0x" << cpu.cur_insn_pc - it->first + it->second.offset;
        }
        throw std::runtime_error(error.str());
    }
    fpsr_sync(&cpu);
}

static char *execute(SMDevice *device, const u8 *storageKey, bool streaming, const char *directory,
                     const char *model, const char *serial, const char *path, const char *arguments,
                     SMProgress keepGoing, SMLog output) {
    struct FPState {
        fenv_t saved;
        FPState() { fegetenv(&saved); }
        ~FPState() {
            fpcr_host_sync(0);
            fesetenv(&saved);
        }
    } state;
    try {
        Kernel kernel;
        output(kernel.nativeBlocks.enabled() ? "[ARM64] JIT\n" : "[ARM64] 解释器\n");
        kernel.streaming = streaming;
        kernel.device = device;
        auto p = std::make_unique<Process>(directory, model, serial, keepGoing, output);
        p->kernel = &kernel;
        if (storageKey) {
            kernel.data =
                std::make_unique<SystemData>(std::string(directory) + "/system-data.aea", storageKey);
            kernel.data->restore(*p);
        }
        if (device->network) {
            kernel.ethernet = std::make_shared<Ethernet>(*p->scratch);
            output("[网络] 已接入虚拟以太网 eth0。\n");
        }
        p->load(path, arguments);
        kernel.run(std::move(p));
        return nullptr;
    } catch (const std::exception &e) {
        return strdup(e.what());
    }
}

char *sm_execute(const char *directory, const char *model, const char *serial, const char *path,
                 const char *arguments, SMProgress keepGoing, SMLog output) {
    SMDevice device;
    return execute(&device, nullptr, false, directory, model, serial, path, arguments, keepGoing, output);
}
char *sm_boot(SMDevice *device, const char *directory, const char *model, const char *serial,
              const uint8_t *storageKey, SMProgress keepGoing, SMLog output) {
    SMDevice::prepareGraphics();
    return execute(device, storageKey, true, directory, model, serial, "/system/bin/init", "--second-stage 0",
                   keepGoing, output);
}
