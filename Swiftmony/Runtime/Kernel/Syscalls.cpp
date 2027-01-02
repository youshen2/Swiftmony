// AArch64 Linux ABI numbers and layouts. No guest syscall or descriptor is forwarded to the host.
#include "Process.hpp"
#include "Binder.hpp"
#include "../Devices/Input.hpp"
#include "Policy.hpp"
#include "../Network/Ethernet.hpp"
#include <atomic>
#include <ctime>
#include <utility>
#include <sys/stat.h>

static timespec fileTime(Process &p) {
    auto ns = p.kernel->clock(0);
    return {(long)(ns / 1000000000), (long)(ns % 1000000000)};
}

std::shared_ptr<Storage> Process::contents(Descriptor &d) {
    if (!d.bytes)
        d.bytes = scratch->contents(d.file);
    return d.bytes;
}

std::string Process::resolve(int base, u64 arg, bool follow, std::string *visible) {
    auto path = stringAt(arg);
    if (path.empty())
        throw std::system_error(ENOENT, std::generic_category());
    if (path.front() != '/') {
        std::string prefix = directories->cwd;
        if (base != -100) {
            auto descriptor = table->get(base);
            if (!descriptor)
                throw std::system_error(EBADF, std::generic_category());
            auto &d = *descriptor;
            if (!S_ISDIR(d.file.mode))
                throw std::system_error(ENOTDIR, std::generic_category());
            prefix = d.directory.empty() ? d.file.path : d.directory;
        }
        path = (prefix == "/" ? "" : prefix) + "/" + path;
    }
    return translate(path, follow, visible);
}

File Process::openFile(const std::string &path, bool follow) {
    if (auto file = findFile(path, follow))
        return std::move(*file);
    throw std::system_error(ENOENT, std::generic_category(), path);
}

// The dynamic linker probes many absent library paths. Keep an ordinary
// miss off the host exception path while still surfacing image I/O errors.
std::optional<File> Process::findFile(const std::string &path, bool follow) {
    auto text = [&](const std::string &s, u32 mode = S_IFREG | 0444) {
        return File{path, mode, s.size(), [s] { return File::Bytes(s.begin(), s.end()); }};
    };
    if (path == "/sys/fs/selinux" || path.starts_with("/sys/fs/selinux/")) {
        if (!kernel->policy)
            kernel->policy = std::make_shared<Policy>(volume);
        return kernel->policy->file(path);
    }
    if (path == "/proc" || path.starts_with("/proc/"))
        return procFile(path, follow);
    if (path.starts_with("/vendor/lib64/") &&
        (path.ends_with("/libEGL_impl.so") || path.ends_with("/libGLESv1_impl.so") ||
         path.ends_with("/libGLESv2_impl.so") || path.ends_with("/libGLESv3_impl.so")))
        return boardFile(path);
    if (path == "/vendor/lib64/libdisplay_composer_vdi_impl.z.so" ||
        path == "/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so" ||
        path == "/vendor/lib64/passthrough/indirect/libOMX_Core.z.so" ||
        path == "/vendor/lib64/libaudio_primary_impl.z.so" ||
        path == "/vendor/lib64/passthrough/indirect/libboard_buffer_helpers.z.so" ||
        path == "/vendor/lib64/passthrough/indirect/libhuks_ca_hdi.z.so" ||
        path == "/vendor/lib64/libpin_auth_interface_service_3.0.z.so" ||
        path == "/vendor/lib64/libuser_auth_interface_service_4.1.z.so" ||
        (isUserAuth() &&
         (path == "/system/lib64/ndk/libteec.so" || path == "/system/lib64/ndk/libuser_auth_tee.z.so")) ||
        (scratch->systemBoot && (path == "/chip_prod/etc/init/hdf_devhost.cfg" ||
                                 path == "/sys_prod/etc/window/resources/display_manager_config.xml" ||
                                 path == "/system/profile/activation_lock.json" ||
                                 path == "/sys_prod/etc/oobe" ||
                                 path == "/sys_prod/etc/oobe/oobe_page.json")))
        return boardFile(path);
    if (path == "/vendor/etc/fstab.swiftmony")
        return text("/dev/swiftmony/misc /misc none none nofail\n");
    if (path == "/vendor/etc/init.swiftmony.cfg")
        return text(
            R"({"jobs":[{"name":"pre-init","cmds":["export PATH /bin:/usr/bin:/system/bin:/vendor/bin"]}]})");
    if (auto it = scratch->nodes.find(path); it != scratch->nodes.end()) {
        if (follow && S_ISLNK(it->second->mode))
            return findFile(translate(path, true));
        return it->second->file(path);
    }
    return volume.find(path, follow);
}

int Process::closeFile(int fd) {
    auto handle = table->get(fd);
    if (!handle)
        return -9;
    if (!handle->eventFile && handle.use_count() == 2 && !(handle->flags & 0x200000))
        notify(handle->file.path, handle->file.mode, (handle->flags & 3) ? 8 : 16);
    if (auto it = kernel->locks.find(handle->number()); it != kernel->locks.end())
        std::erase_if(it->second, [&](auto &lock) { return lock.pid == pid; });
    return table->close(fd);
}

s64 Process::filesCall() {
    auto x = cpu.x;
    int fd = (int)x[0];
    u64 nr = x[8];
    auto handle = nr == 436 || nr == 57 ? nullptr : table->get(fd);
    std::string visible;
    auto open = [&](File f, int flags, std::shared_ptr<Storage> data = {}) {
        auto d = std::make_shared<Descriptor>(std::move(f), flags, std::move(data));
        d->inode = scratch->inode(d->file.path);
        if (S_ISDIR(d->file.mode))
            d->directory = visible;
        if (d->file.path.starts_with("/proc/") && d->file.path.find("/ns/") != std::string::npos) {
            auto id = std::stoi(d->file.path.substr(6));
            if (auto it = kernel->tasks.find(id); it != kernel->tasks.end()) {
                if (d->file.path.ends_with("/ns/mnt"))
                    d->mountNamespace = it->second->mounts;
                if (d->file.path.ends_with("/ns/uts"))
                    d->utsNamespace = it->second->uts;
            }
        }
        if (d->file.path == "/dev/binder")
            d->binderIndex = 0;
        if (d->file.path == "/dev/hwbinder")
            d->binderIndex = 1;
        if (d->file.path == "/dev/vndbinder")
            d->binderIndex = 2;
        if (d->file.path == "/dev/ashmem")
            d->bytes = std::make_shared<Storage>(scratch->available);
        if (d->file.path == "/dev/motionhub")
            d->motion = std::make_shared<MotionHub>();
        if (d->motion || d->file.path == "/dev/ar" || d->file.path == "/dev/watchdog") {
            auto &node = *d->inode;
            if (!(capabilities[0] & 2) && uid != (int)node.uid && gid != (int)node.gid &&
                std::find(groups.begin(), groups.end(), node.gid) == groups.end())
                return -13;
        }
        if (d->file.path == "/dev/watchdog") {
            auto &wd = kernel->watchdog;
            if (!wd.owner.expired())
                return -16;
            wd.owner = d;
            wd.enabled = true;
            wd.ping(now());
        }
        if (d->file.path == "/dev/input/event0" || d->file.path == "/dev/input/event1" ||
            d->file.path == "/dev/input/event2" || d->file.path == "/dev/input/event3") {
            d->input = std::make_shared<InputStream>();
            d->input->index = d->file.path.back() - '0';
            kernel->inputs.push_back(d->input);
        }
        auto result = addFile(d, flags);
        if (result >= 0 && d->input && d->input->index == 2 && !(flags & 1))
            kernel->keyboardOpened();
        if (result >= 0 && d->file.path.ends_with(".hap") && group->name == "foundation" &&
            S_ISREG(d->file.mode))
            kernel->packagesOpened.insert(d->file.path);
        if (result >= 0)
            notify(d->file.path, d->file.mode, 0x20);
        return result;
    };
    if (nr == 436) {
        u32 first = (u32)x[0], last = (u32)x[1];
        if (first > last || (x[2] & ~6ull))
            return -22;
        if ((x[2] & 2) && table.use_count() > 1)
            table = std::make_shared<DescriptorTable>(*table);
        if (first < DescriptorTable::limit) {
            for (auto it = table->files.lower_bound((int)first);
                 it != table->files.end() && (u32)it->first <= last;) {
                int n = (it++)->first;
                if (x[2] & 4)
                    table->closeOnExec.insert(n);
                else
                    closeFile(n);
            }
        }
        return 0;
    }
    if (nr == 279) {
        auto storage = std::make_shared<Storage>(scratch->available);
        if (!(x[1] & 2))
            storage->seals = 1;
        return open({"memfd:" + stringAt(x[0]), S_IFREG | 0600, 0, {}}, 2 | ((x[1] & 1) ? 0x80000 : 0),
                    std::move(storage));
    }
    if (nr == 47) { // fallocate, used by the app database and journal writers
        if (!handle || !handle->writable())
            return -9;
        auto &file = *handle->bytes;
        int mode = (int)x[1];
        u64 start = x[2], length = x[3];
        if ((s64)start < 0 || (s64)length <= 0)
            return -22;
        if (length > INT64_MAX - start)
            return -27;
        if (!file.verityDigest.empty() || (file.seals & 24))
            return -1;
        u64 end = start + length;
        if (mode == 3 || mode == 17) // PUNCH_HOLE or ZERO_RANGE with KEEP_SIZE
            end = std::min<u64>(end, file.length);
        else if (mode != 0 && mode != 16)
            return -95;
        if (end > file.length) {
            if (file.seals & 4)
                return -1;
            if (!file.resize(end))
                return -28;
        }
        if (mode && start < end)
            memset(file.bytes.data() + start, 0, end - start);
        if (handle->inode)
            handle->inode->changed = handle->inode->modified = fileTime(*this);
        notify(handle->file.path, handle->file.mode, 2);
        return 0;
    }
    if (nr == 45 || nr == 46) {
        if ((s64)x[1] < 0)
            return -22;
        if (nr == 45) {
            auto file = openFile(resolve(-100, x[0], true));
            if (S_ISDIR(file.mode))
                return -21;
            if (!S_ISREG(file.mode))
                return -22;
            auto node = scratch->inode(file.path);
            if (!node || !node->data || !node->data->available)
                return -30;
            handle = std::make_shared<Descriptor>(std::move(file), 1, node->data);
            handle->inode = node;
        }
        if (!handle || (handle->flags & 0x200000))
            return -9;
        if (!handle->writable())
            return -22;
        auto &storage = *handle->bytes;
        if (!storage.verityDigest.empty())
            return -1;
        if ((x[1] < storage.length && (storage.seals & 2)) || (x[1] > storage.length && (storage.seals & 4)))
            return -1;
        if (!storage.resize(x[1]))
            return -28;
        if (handle->inode)
            handle->inode->changed = handle->inode->modified = fileTime(*this);
        notify(handle->file.path, handle->file.mode, 2);
        return 0;
    }
    if (nr == 33)
        return createNode(resolve(fd, x[1]), (u32)x[2] | ((x[2] & S_IFMT) ? 0 : S_IFREG));
    if (nr == 36) {
        auto path = resolve((int)x[1], x[2]);
        auto value = stringAt(x[0]);
        if (value.empty())
            return -2;
        if (auto rc = createNode(path, S_IFLNK | 0777))
            return rc;
        scratch->nodes.at(path)->data = std::make_shared<Storage>(File::Bytes(value.begin(), value.end()));
        notify(path, S_IFLNK, 0x100);
        return 0;
    }
    if (nr == 37) {
        if (x[4] & ~0x1400ull)
            return -22;
        bool empty = (x[4] & 0x1000) && !get<char>(x[1]);
        if (empty && !handle)
            return -9;
        auto from = empty ? handle->file.path : resolve(fd, x[1], x[4] & 0x400);
        auto node = empty ? handle->inode : scratch->inode(from);
        if (!node) {
            if (!empty)
                openFile(from, false);
            return -30;
        }
        if (!node->links)
            return -2;
        if (!S_ISREG(node->mode) || !node->data || !node->data->available ||
            (uid && uid != node->uid && !(capabilities[0] & (1u << 3))))
            return -1;
        auto dest = resolve((int)x[2], x[3]);
        if (auto rc = scratch->link(from, dest, node))
            return rc;
        node->changed = fileTime(*this);
        notify(from, node->mode, 4);
        notify(dest, node->mode, 0x100);
        return 0;
    }
    if (nr == 38 || nr == 276) {
        auto from = resolve(fd, x[1]), to = resolve((int)x[2], x[3]);
        auto rc = scratch->rename(from, to, nr == 276 ? (u32)x[4] : 0);
        if (!rc && !scratch->nodes.contains(from)) {
            auto &node = *scratch->nodes.at(to);
            node.changed = fileTime(*this);
            auto mode = node.mode;
            notify(from, mode, 0x40, ++kernel->renameCookie);
            notify(to, mode, 0x80, kernel->renameCookie);
        }
        return rc;
    }
    if (nr == 34 || nr == 35 || nr == 52 || nr == 53 || nr == 54 || nr == 55) {
        bool byFd = nr == 52 || nr == 55;
        if (byFd && (!handle || (handle->flags & 0x200000)))
            return -9;
        auto path = byFd ? handle->file.path : resolve(fd, x[1]);
        if (nr == 53 || (nr == 54 && !(x[4] & 0x100)))
            path = openFile(path).path;
        if (nr == 34) {
            auto rc = createNode(path, S_IFDIR | (x[2] & 07777));
            if (!rc)
                notify(path, S_IFDIR, 0x100);
            return rc;
        }
        auto node = byFd ? handle->inode : scratch->inode(path);
        if (!node)
            return -2;
        if (nr == 35) {
            if (x[2] & ~0x200ull)
                return -22;
            if (S_ISDIR(node->mode) != bool(x[2] & 0x200))
                return S_ISDIR(node->mode) ? -21 : -20;
            if (node->control)
                return -1;
            if (scratch->cgroups.contains(path))
                if (auto rc = removeGroup(path))
                    return rc;
            if (Scratch::configGroup(Scratch::parent(path))) {
                scratch->nodes.erase(path + "/appid");
                scratch->nodes.erase(path + "/debug_type");
            }
            auto next = scratch->nodes.lower_bound(path + "/");
            if (next != scratch->nodes.end() && next->first.starts_with(path + "/"))
                return -39;
            scratch->sockets.erase(path);
            --node->links;
            node->changed = fileTime(*this);
            notify(path, node->mode, 0x200);
            scratch->nodes.erase(path);
        } else if (nr == 52 || nr == 53) {
            node->mode = (node->mode & S_IFMT) | (x[byFd ? 1 : 2] & 07777);
        } else {
            int user = (int)x[byFd ? 1 : 2], group = (int)x[byFd ? 2 : 3];
            if (user != -1)
                node->uid = user;
            if (group != -1)
                node->gid = group;
        }
        if (nr != 35) {
            node->changed = fileTime(*this);
            notify(path, node->mode, 4);
        }
        return 0;
    }
    if (nr == 24 || nr == 23 || nr == 25) {
        if (!handle)
            return -9;
        if (nr == 23)
            return addFile(handle);
        if (nr == 24) {
            if ((x[2] & ~0x80000ull) || (int)x[1] == fd)
                return -22;
            if ((u32)x[1] >= group->limits[7].current)
                return -9;
            closeFile((int)x[1]);
            return addFile(handle, (int)x[2], (int)x[1]);
        }
        if ((handle->flags & 0x200000) && x[1] > 3 && x[1] != 1030)
            return -9;
        switch (x[1]) {
        case 0:
        case 1030:
            if ((u32)x[2] >= group->limits[7].current)
                return -22;
            return addFile(handle, x[1] ? 0x80000 : 0, (int)x[2]);
        case 1:
            return table->closeOnExec.contains(fd);
        case 2:
            if (x[2] & 1)
                table->closeOnExec.insert(fd);
            else
                table->closeOnExec.erase(fd);
            return 0;
        case 5:
        case 6:
        case 7:
            return lockCall();
        case 1033:
        case 1034: {
            if (!handle->file.path.starts_with("memfd:"))
                return -22;
            auto &storage = *handle->bytes;
            if (x[1] == 1034)
                return storage.seals;
            if (storage.seals & 1)
                return -1;
            if (x[2] & ~31ull)
                return -22;
            if (x[2] & 8) {
                std::set<AddressSpace *> spaces;
                for (auto &[_, task] : kernel->tasks) {
                    if (!spaces.insert(task->vm.get()).second)
                        continue;
                    for (auto &[addr, r] : task->vm->regions)
                        if (r.shared && (r.protection & Write) && r.file == handle->bytes)
                            return -16;
                }
            }
            storage.seals |= (u32)x[2];
            return 0;
        }
        case 3:
            return handle->flags;
        case 4:
            handle->flags = (handle->flags & 3) | ((int)x[2] & ~3);
            return 0;
        default:
            return -22;
        }
    }
    if (nr == 17) {
        auto &cwd = directories->cwd;
        if (x[1] <= cwd.size())
            return -34;
        put(x[0], cwd.c_str(), cwd.size() + 1);
        return cwd.size() + 1;
    }
    if (nr == 49 || nr == 50) {
        if (nr == 50 && !handle)
            return -9;
        auto f = nr == 49 ? openFile(resolve(-100, x[0], true, &visible)) : handle->file;
        if (!S_ISDIR(f.mode))
            return -20;
        directories->cwd = nr == 49 ? visible : handle->directory;
        return 0;
    }
    if (nr == 48 || nr == 439) {
        u32 mode = (u32)x[2], flags = nr == 439 ? (u32)x[3] : 0;
        if ((mode & ~7u) || (flags & ~0x1300u))
            return -22;
        bool follow = !(flags & 0x100);
        bool empty = (flags & 0x1000) && !get<char>(x[1]);
        if (empty && fd != -100 && !handle)
            return -9;
        bool byFd = empty && fd != -100;
        auto target = byFd ? std::optional{handle->file}
                           : findFile(empty ? translate(directories->cwd, true) : resolve(fd, x[1], follow),
                                      follow);
        if (!target)
            return -2;
        auto &file = *target;
        if (!mode || S_ISLNK(file.mode))
            return 0;
        auto node = byFd ? handle->inode : scratch->inode(file.path);
        u32 bits = node ? node->mode : file.mode;
        if ((mode & 1) && S_ISREG(bits) && !(bits & 0111))
            return -13;
        if ((mode & 2) && !node && !file.path.starts_with("/proc/") && !file.path.starts_with("/sys/"))
            return -30;
        bool override = flags & 0x200 ? (capabilities[0] & 2) != 0 : !uid;
        if (override)
            return 0;
        int owner = node ? (int)node->uid : 0, groupId = node ? (int)node->gid : 0;
        bool member = gid == groupId || std::find(groups.begin(), groups.end(), groupId) != groups.end();
        bits >>= uid == owner ? 6 : member ? 3 : 0;
        return (bits & mode) == mode ? 0 : -13;
    }
    if (nr == 56 || nr == 437) {
        u64 flags = x[2], mode = x[3], restrictions = 0;
        if (nr == 437) {
            struct OpenHow { u64 flags, mode, resolve; };
            if (x[3] < sizeof(OpenHow))
                return -22;
            if (x[3] > pageSize)
                return -7;
            auto how = get<OpenHow>(x[2]);
            for (size_t i = sizeof how; i < x[3]; ++i)
                if (get<u8>(x[2] + i))
                    return -7;
            flags = how.flags;
            mode = how.mode;
            restrictions = how.resolve;
            if (flags & ~0x3fffffull || (flags & 3) == 3 || (mode && !(flags & 64)) ||
                mode & ~07777ull || ((flags & 0x200000) && (flags & ~0x28c000ull)))
                return -22;
        }
        if (flags & 0x200000)
            flags &= 0x28c000; // O_PATH retains only directory, no-follow and close-on-exec.
        if ((flags & 0x4040) == 0x4040)
            return -22;
        bool follow = !(flags & 0x8000) && (flags & 192) != 192;
        std::string path;
        if (nr == 437) {
            if (int rc = resolveOpen(fd, x[1], flags, restrictions, path, visible))
                return rc;
        } else {
            path = resolve(fd, x[1], follow, &visible);
        }
        if ((flags & 64) && scratch->nodes.contains(Scratch::parent(path))) {
            int rc = createNode(path, S_IFREG | (mode & 07777));
            if (rc && (rc != -17 || (flags & 128)))
                return rc;
            if (!rc)
                notify(path, S_IFREG, 0x100);
        }
        auto target = findFile(path, follow);
        if (!target)
            return -2;
        auto &f = *target;
        if (S_ISDIR(f.mode) && (flags & (3 | 64 | 512)))
            return -21;
        if (S_ISLNK(f.mode) && !(flags & 0x200000))
            return -40;
        // Search-only directories (notably appspawn's 0711 sandbox roots)
        // permit known paths, but opening them for enumeration requires read.
        bool readDir = !(flags & 0x200000);
        if (S_ISDIR(f.mode) && readDir && !(capabilities[0] & 6)) {
            if (auto it = scratch->nodes.find(f.path); it != scratch->nodes.end()) {
                auto &entry = *it->second;
                bool inGroup = entry.gid == (u32)gid ||
                               std::find(groups.begin(), groups.end(), (int)entry.gid) != groups.end();
                u32 readBit = entry.uid == (u32)uid ? 0400 : inGroup ? 0040 : 0004;
                if (!(entry.mode & readBit))
                    return -13;
            }
        }
        path = f.path;
        if (path == "/dev/swiftmony/keys" && ((flags & 3) || !(isKeyStore() || isUserAuth())))
            return -13;
        if ((flags & 0x4000) && !S_ISDIR(f.mode))
            return -20;
        if (flags & 0x200000) {
            auto d = std::make_shared<Descriptor>(std::move(f), (int)flags & 0x20c000);
            d->inode = scratch->inode(path);
            d->directory = visible;
            return addFile(d, (int)flags);
        }
        if (auto it = scratch->nodes.find(path); it != scratch->nodes.end() && it->second->control) {
            if ((flags & 3) && !(f.mode & 0222))
                return -13;
            auto d = std::make_shared<Descriptor>(std::move(f), (int)flags);
            d->control = true;
            d->inode = it->second;
            return addFile(d, (int)flags);
        }
        if (auto it = scratch->nodes.find(path); it != scratch->nodes.end() && it->second->data) {
            auto b = it->second->data;
            bool writable = (flags & 3) != 0;
            if ((writable || (flags & 512)) && !b->verityDigest.empty())
                return -1;
            if (writable && path.starts_with("/sys/devices/virtual/") && path.ends_with("/uevent")) {
                if (uid && uid != 1004)
                    return -13;
                return open(std::move(f), (int)flags, b);
            }
            if (writable && !b->available)
                return -30;
            if (writable && (flags & 512)) {
                b->resize(0);
                it->second->modified = it->second->changed = fileTime(*this);
                notify(path, f.mode, 2);
            }
            return open(std::move(f), (int)flags, b);
        }
        if ((flags & 3) && !S_ISCHR(f.mode) &&
            !((f.path.starts_with("/proc/") || f.path.starts_with("/sys/fs/selinux/")) && (f.mode & 0222)))
            return -30;
        return open(std::move(f), (int)flags);
    }
    if (nr == 78) {
        auto f = handle && !get<char>(x[1]) ? std::optional{handle->file} : findFile(resolve(fd, x[1]), false);
        if (!f)
            return -2;
        if (!S_ISLNK(f->mode) || !x[3])
            return -22;
        auto b = f->read();
        u64 n = std::min<u64>(b.size(), x[3]);
        put(x[2], b.data(), n);
        return n;
    }
    if (nr == 88) {
        bool byFd = !x[1] || ((x[3] & 0x1000) && !get<char>(x[1]));
        if (byFd && !handle)
            return -9;
        auto path = byFd ? handle->file.path : resolve(fd, x[1], !(x[3] & 0x100));
        auto node = byFd ? handle->inode : scratch->inode(path);
        if (!node)
            return -2;
        auto current = fileTime(*this);
        auto times = x[2] ? get<std::array<timespec, 2>>(x[2]) : std::array{current, current};
        auto &entry = *node;
        for (int i = 0; i < 2; ++i) {
            if (times[i].tv_nsec == 0x3fffffff)
                times[i] = current;
            else if (times[i].tv_nsec == 0x3ffffffe)
                times[i] = i ? entry.modified : entry.accessed;
            else if ((u64)times[i].tv_nsec >= 1000000000)
                return -22;
        }
        entry.accessed = times[0];
        entry.modified = times[1];
        entry.changed = current;
        notify(path, entry.mode, 4);
        return 0;
    }
    if (nr == 79 || nr == 80 || nr == 291) {
        File f;
        auto flags = x[nr == 291 ? 2 : 3];
        bool byFd = nr == 80 || ((flags & 0x1000) && !get<char>(x[1]));
        if (!byFd) {
            bool follow = !(flags & 0x100);
            auto target = findFile(resolve(fd, x[1], follow), follow);
            if (!target)
                return -2;
            f = std::move(*target);
        } else if (handle) {
            auto &desc = *handle;
            f = desc.file;
            if (desc.inode && desc.inode->data)
                f.size = desc.inode->data->length;
            else if (desc.bytes)
                f.size = desc.bytes->length;
        } else
            return -9;
        // AArch64 struct stat is 128 bytes.
        u64 st[16] = {1,
                      std::hash<std::string>{}(f.path),
                      u64(f.mode) | (1ull << 32),
                      0,
                      0,
                      0,
                      f.size,
                      4096,
                      (f.size + 511) / 512};
        auto inode = byFd ? handle->inode : scratch->inode(f.path);
        if (inode) {
            st[1] = inode->id;
            st[2] = inode->mode | (u64(inode->links) << 32);
            st[3] = inode->uid | (u64(inode->gid) << 32);
            memcpy(st + 9, &inode->accessed, 16);
            memcpy(st + 11, &inode->modified, 16);
            memcpy(st + 13, &inode->changed, 16);
        }
        if (f.path == "/dev/block/by-name/userdata")
            st[4] = 1;
        else if (f.path.starts_with("/dev/input/event"))
            st[4] = (13 << 8) | (64 + f.path.back() - '0');
        else if (S_ISCHR(f.mode)) {
            // Linux misc devices must have a stable, non-zero st_rdev. OHOS libutils
            // compares this value before accepting a transferred ashmem descriptor.
            static const std::map<std::string, int> misc = {{"/dev/watchdog", 130},
                                                            {"/dev/ashmem", 58},
                                                            {"/dev/binder", 59},
                                                            {"/dev/hwbinder", 60},
                                                            {"/dev/vndbinder", 61},
                                                            {"/dev/access_token_id", 62},
                                                            {"/dev/swiftmony/gpu", 63},
                                                            {"/dev/swiftmony/display", 64},
                                                            {"/dev/swiftmony/keys", 65},
                                                            {"/dev/swiftmony/video", 66},
                                                            {"/dev/swiftmony/audio", 67},
                                                            {"/dev/motionhub", 68},
                                                            {"/dev/ar", 69}};
            auto entry = misc.find(f.path);
            if (entry != misc.end())
                st[4] = (10 << 8) | entry->second;
        }
        if (nr == 291) {
            // struct statx, STATX_BASIC_STATS. The guest volume uses small device IDs.
            u64 info[32] = {0x7ff | (st[7] << 32),
                            0,
                            (st[2] >> 32) | (st[3] << 32),
                            (st[3] >> 32) | (st[2] << 32),
                            st[1],
                            st[6],
                            st[8],
                            0,
                            st[9],
                            st[10],
                            0,
                            0,
                            st[13],
                            st[14],
                            st[11],
                            st[12],
                            (st[4] >> 8) | ((st[4] & 255) << 32),
                            st[0] << 32};
            if (S_ISREG(f.mode) && f.path.starts_with("/data/app/")) {
                info[7] |= 0x100000; // STATX_ATTR_VERITY is supported on the virtual application volume.
                auto bytes = inode ? inode->data : nullptr;
                if (bytes && !bytes->verityDigest.empty())
                    info[1] |= 0x100000;
            }
            put(x[4], info, sizeof info);
        } else
            put(nr == 79 ? x[2] : x[1], st, sizeof st);
        return 0;
    }
    if (nr == 57)
        return closeFile(fd);
    if (!handle)
        return -9;
    auto &d = *handle;
    if (d.flags & 0x200000)
        return -9;
    if (d.observedPid)
        return nr == 29 ? -25 : -22;
    if (d.motion) {
        // The virtual board is stationary. Keep motion subscriptions per
        // open file, with no synthetic steps, rotations or pickup events.
        if (nr == 63) {
            if ((d.flags & 3) == 1)
                return -9;
            if (!x[2])
                return 0;
            return d.flags & 04000 ? -11 : waitForIO(d);
        }
        if (nr == 29) {
            constexpr u32 start = 0x4002b101, stop = 0x4002b102, configure = 0x4002b107;
            u32 request = (u32)x[1];
            if (request != start && request != stop && request != configure)
                return -25;
            auto type = get<u16>(x[2]);
            if (type >= d.motion->enabled.size())
                return -22;
            if (request != configure)
                d.motion->enabled.set(type, request == start);
            return 0;
        }
    }
    if (d.notifications && (nr == 29 || nr == 63))
        return notificationCall();
    if (d.input && (nr == 63 || (nr == 29 && ((x[1] >> 8) & 255) == 'E')))
        return inputCall(d);
    if (nr == 29) {
        if (d.file.path == "/dev/ar") {
            if ((u32)x[1] != 0x464cfff4) // FLP_IOCTL_COMMON_SETPID
                return -25;
            d.activityPort = get<u32>(x[2]);
            return 0;
        }
        if (d.file.path == "/dev/watchdog")
            return kernel->watchdog.control(*this, (u32)x[1], x[2]);
        if (d.file.path.starts_with("/proc/") && d.file.path.ends_with("/sched_qos_ctrl"))
            return qosCall((u32)x[1], x[2]);
        // FS_IOC_FSGETXATTR / FS_IOC_FSSETXATTR. The storage daemon tags
        // a data directory and its future children with a project number.
        if ((u32)x[1] == 0x801c581f || (u32)x[1] == 0x401c5820) {
            struct Project {
                u32 flags, extent, extents, id, cowExtent, pad[2];
            };
            if (!d.inode)
                return -95;
            auto &node = *d.inode;
            if ((u32)x[1] == 0x801c581f) {
                Project info{node.inheritProject ? 0x200u : 0, 0, 0, node.project, 0, {}};
                put(x[2], &info, sizeof info);
            } else {
                if (uid != node.uid && !(capabilities[0] & (1u << 3)) && label != "u:r:storage_daemon:s0")
                    return -1;
                auto info = get<Project>(x[2]);
                if (info.flags & ~0x200u)
                    return -95;
                node.project = info.id;
                node.inheritProject = (info.flags & 0x200) && S_ISDIR(node.mode);
            }
            return 0;
        }
        if (((x[1] >> 8) & 255) == 'f' && S_ISREG(d.file.mode))
            return verityCall(d, (u32)x[1], x[2]);
        if (d.file.path == "/dev/swiftmony/keys") {
            if (x[1] == 0x5350 && isKeyStore())
                put(x[2], kernel->mainKey.data(), kernel->mainKey.size());
            else if (x[1] == 0x5351 && (isKeyStore() || isUserAuth()))
                put(x[2], kernel->authKey.data(), kernel->authKey.size());
            else
                return -13;
            return 0;
        }
        // musl implements if_nametoindex using a local datagram socket.
        if (d.socket && (d.socket->internet || (!network && kernel->ethernet && (x[1] & 0xff00) == 0x8900)))
            return InternetSocket::control(*this, *d.socket);
        if (d.file.path == "/dev/swiftmony/gpu")
            return graphicsCall((u32)x[1], x[2]);
        if (d.file.path == "/dev/swiftmony/video")
            return videoCall(d, (u32)x[1], x[2]);
        if (d.file.path == "/dev/swiftmony/audio")
            return audioCall(d, (u32)x[1], x[2]);
        if (d.file.path == "/dev/swiftmony/display" || (x[1] >= 0x5310 && x[1] <= 0x5313))
            return displayCall(d, (u32)x[1], x[2]);
        if (d.binderIndex >= 0)
            return kernel->binder(d.binderIndex).ioctl(*this, (u32)x[1], x[2], d.flags & 0x800);
        if (d.file.path == "/dev/access_token_id")
            return tokenCall((u32)x[1], x[2]);
        if (d.file.path == "/dev/ashmem" && ((x[1] >> 8) & 255) == 0x77) {
            auto &s = *d.bytes;
            switch (x[1] & 255) {
            case 1:
                s.name = stringAt(x[2]).substr(0, 255);
                return 0;
            case 2:
                put(x[2], s.name.c_str(), s.name.size() + 1);
                return 0;
            case 3:
                return s.resize(x[2]) ? 0 : -12;
            case 4:
                return s.length;
            case 5:
                if ((x[2] & s.access) != x[2])
                    return -22;
                s.access = (u32)x[2];
                return 0;
            case 6:
                return s.access;
            case 7:
            case 8:
                return 0;
            case 9:
                return 1;
            }
        }
        if (x[1] == 0x5421) {
            d.flags = (d.flags & ~0x800) | (get<int>(x[2]) ? 0x800 : 0);
            return 0;
        }
        return -25;
    }
    if (d.socket && (nr >= 63 && nr <= 66))
        return socketCall();
    if (d.events && (nr == 63 || nr == 64))
        return eventCall();
    if (nr == 64 || nr == 66 || nr == 68) {
        auto *desc = handle.get();
        auto write = [&](u64 address, u64 length) -> s64 {
            // The firmware loader supplies the complete compiled policy in one write.
            bool policyLoad = d.file.path == "/sys/fs/selinux/load";
            auto n = std::min<u64>(length, policyLoad ? 16 << 20 : 262144);
            std::string s(n, '\0');
            if (!transfer(address, s.data(), n, false, Read))
                return -14;
            if (d.file.path == "/dev/watchdog") {
                if (!(d.flags & 3))
                    return -9;
                if (n)
                    kernel->watchdog.ping(now());
                return n;
            }
            if (d.control)
                return (d.flags & 3) ? writeControl(d.file.path, std::move(s)) : -9;
            if (policyLoad) {
                if (pid != 1 || uid)
                    return -13;
                auto expected = volume.lookup("/vendor/etc/selinux/prebuild_sepolicy/policy.31").read();
                if (expected.size() != n || memcmp(s.data(), expected.data(), n))
                    return -22;
                // Access-vector rules were resolved from this image's CIL at mount time.
                auto &page = kernel->policy->status->bytes;
                u32 version;
                memcpy(&version, page.data() + 12, 4);
                ++version;
                memcpy(page.data() + 12, &version, 4);
                return n;
            }
            if (d.file.path.starts_with("/sys/fs/selinux/") && kernel->policy)
                return kernel->policy->request(d, s);
            if (d.file.path.starts_with("/sys/devices/virtual/") && d.file.path.ends_with("/uevent")) {
                if (!(d.flags & 3))
                    return -9;
                if (auto end = s.find_first_of("\n\0", 0, 2); end != s.npos)
                    s.resize(end);
                if (s != "add" && s != "change" && s != "remove")
                    return -22;
                scratch->emitUevent(d.file.path, s);
                return n;
            }
            if (d.file.path.starts_with("/proc/"))
                return (d.flags & 3) ? writeProc(d.file.path, s) : -9;
            if (d.writable()) {
                auto &b = *d.bytes;
                u64 offset = nr == 68 ? x[3] : (d.flags & 1024) ? b.length : d.offset;
                if ((b.seals & 24) || ((b.seals & 4) && offset + n > b.length))
                    return -1;
                if (offset > UINT64_MAX - n || (offset + n > b.length && !b.resize(offset + n)))
                    return -28;
                if (n)
                    memcpy(b.bytes.data() + offset, s.data(), n);
                if (n)
                    notify(d.file.path, d.file.mode, 2);
                if (d.inode)
                    d.inode->modified = d.inode->changed = fileTime(*this);
                if (nr != 68)
                    d.offset = offset + n;
            } else if (desc->file.path == "/dev/console" || desc->file.path == "/dev/kmsg" ||
                       desc->file.path == "/dev/tty") {
                if (desc->file.path == "/dev/kmsg" && !s.ends_with("\n"))
                    s += '\n';
                log(s);
            } else if (desc->file.path != "/dev/null")
                return -9;
            return n;
        };
        if (nr != 66)
            return write(x[1], x[2]);
        if (x[2] > 1024)
            return -22;
        s64 total = 0;
        for (u64 i = 0; i < x[2]; i++) {
            auto ptr = x[1] + i * 16;
            s64 n = write(get<u64>(ptr), get<u64>(ptr + 8));
            if (n < 0)
                return n;
            total += n;
        }
        return total;
    }
    if (nr == 62) {
        s64 pos = (x[2] == 2 ? (d.bytes ? d.bytes->length : d.file.size) : x[2] == 1 ? d.offset : 0) + x[1];
        if (pos < 0 || x[2] > 2)
            return -22;
        d.offset = pos;
        return pos;
    }
    if (nr == 61) {
        std::vector<File> entries;
        if (d.file.path.starts_with("/sys/fs/selinux") && kernel->policy)
            entries = kernel->policy->list(d.file.path);
        else if (d.file.path == "/proc" || d.file.path.starts_with("/proc/"))
            entries = listProc(d.file.path);
        else if (!scratch->nodes.contains(d.file.path)) {
            // init imports the virtual board configuration instead of the physical SoC boot jobs.
            if (scratch->systemBoot && d.file.path == "/chip_prod/etc/init") {
                // The virtual board has HDF hosts, but no Kirin camera or flash controller.
                entries.push_back(openFile("/chip_prod/etc/init/hdf_devhost.cfg"));
            } else if (!scratch->systemBoot || d.file.path != "/vendor/etc/init") {
                try {
                    entries = volume.list(d.file.path);
                } catch (const std::system_error &e) {
                    if (!(scratch->systemBoot && d.file.path == "/sys_prod/etc/oobe" &&
                          e.code().value() == ENOENT))
                        throw;
                }
                if (scratch->systemBoot) {
                    auto ensure = [&](const std::string &child) {
                        if (std::none_of(entries.begin(), entries.end(),
                                         [&](const File &item) { return item.path == child; }))
                            entries.push_back(openFile(child));
                    };
                    if (d.file.path == "/sys_prod/etc")
                        ensure("/sys_prod/etc/oobe");
                    else if (d.file.path == "/sys_prod/etc/oobe")
                        ensure("/sys_prod/etc/oobe/oobe_page.json");
                }
            }
        }
        if (d.file.path == "/" || scratch->nodes.contains(d.file.path)) {
            auto prefix = d.file.path == "/" ? "/" : d.file.path + "/";
            auto &nodes = scratch->nodes;
            for (auto it = nodes.lower_bound(prefix); it != nodes.end() && it->first.starts_with(prefix);) {
                const auto &[path, node] = *it;
                auto slash = path.find('/', prefix.size());
                if (slash == std::string::npos) {
                    entries.push_back(node->file(path));
                    ++it;
                } else {
                    // All descendants sort together. Seek past the final '/' prefix.
                    auto after = path.substr(0, slash + 1);
                    ++after.back();
                    it = nodes.lower_bound(after);
                }
            }
        }
        u64 used = 0;
        while (d.offset < entries.size()) {
            auto &item = entries[d.offset];
            auto name = item.path.substr(item.path.find_last_of('/') + 1);
            u16 len = (u16)((19 + name.size() + 1 + 7) & ~7);
            if (used + len > x[2])
                break;
            u64 next = d.offset + 1, ino = scratch->number(item.path), p = x[1] + used;
            u8 type = item.mode >> 12;
            put(p, &ino, 8);
            put(p + 8, &next, 8);
            put(p + 16, &len, 2);
            put(p + 18, &type, 1);
            put(p + 19, name.c_str(), name.size() + 1);
            d.offset++;
            used += len;
        }
        return used;
    }
    if (nr == 63 || nr == 67 || nr == 65) {
        if (S_ISDIR(d.file.mode))
            return -21;
        auto read = [&](u64 dest, u64 count, u64 offset) -> u64 {
            if (d.control && !offset) {
                auto data = kernel->ethernet && d.file.path.starts_with("/sys/devices/virtual/net/")
                                ? kernel->ethernet->attribute(d.file.path)
                                : readControl(d.file.path);
                d.bytes = std::make_shared<Storage>(File::Bytes(data.begin(), data.end()));
            }
            if (d.file.path == "/dev/ar") {
                // The activity HAL reads a 32-bit count followed by the
                // supported recognizers. This board has no physical sensors.
                u32 available = 0;
                if (offset >= sizeof available)
                    return 0;
                auto n = std::min<u64>(count, sizeof available - offset);
                put(dest, &available, n);
                return n;
            }
            if (S_ISCHR(d.file.mode) && d.file.path != "/dev/zero" && d.file.path != "/dev/random" &&
                d.file.path != "/dev/urandom")
                return 0;
            if (S_ISCHR(d.file.mode)) {
                File::Bytes b(std::min<u64>(count, 65536));
                if (d.file.path != "/dev/zero")
                    arc4random_buf(b.data(), b.size());
                put(dest, b.data(), b.size());
                return b.size();
            }
            u64 n;
            if (!d.bytes && d.file.readRange) {
                auto chunk = d.file.readRange(offset, count);
                n = chunk.size();
                put(dest, chunk.data(), n);
            } else {
                const auto &b = *contents(d);
                if (offset >= b.length)
                    return 0;
                n = std::min<u64>(count, b.length - offset);
                put(dest, b.bytes.data(offset, n), n);
            }
            if (n && !d.eventFile)
                notify(d.file.path, d.file.mode, 1);
            return n;
        };
        if (nr == 67)
            return read(x[1], x[2], x[3]);
        if (nr == 63) {
            u64 n = read(x[1], x[2], d.offset);
            d.offset += n;
            return n;
        }
        if (x[2] > 1024)
            return -22;
        u64 total = 0;
        for (u64 i = 0; i < x[2]; i++) {
            u64 p = x[1] + i * 16;
            u64 n = read(get<u64>(p), get<u64>(p + 8), d.offset);
            total += n;
            d.offset += n;
        }
        return total;
    }
    return -38;
}

s64 Process::syscall() {
    auto x = cpu.x;
    switch (x[8]) {
    case 5:
    case 6:
    case 7:
    case 8:
    case 9:
    case 10:
    case 11:
    case 12:
    case 13:
    case 14:
    case 15:
    case 16:
        return xattrCall();
    case 81:
        return 0;
    case 26:
    case 27:
    case 28:
    case 262:
    case 263:
        return notificationCall();
    case 71:
    case 285:
        return copyFile();
    case 39:
    case 40:
    case 41:
    case 51:
    case 97:
    case 268:
        return mountCall();
    case 32: {
        auto file = table->get((int)x[0]);
        if (!file || (file->flags & 0x200000))
            return -9;
        int type = (int)x[1] & ~4;
        if (type != 1 && type != 2 && type != 8)
            return -22;
        if (type != 8) {
            std::set<DescriptorTable *> seen;
            for (auto &[_, t] : kernel->tasks) {
                if (!seen.insert(t->table.get()).second)
                    continue;
                for (auto &[fd, other] : t->table->files)
                    if (other != file && other->flockType && (type == 2 || other->flockType == 2) &&
                        other->number() == file->number())
                        return (x[1] & 4) ? -11 : suspend(Wait::IO);
            }
        }
        file->flockType = type == 8 ? 0 : type;
        ++kernel->revision;
        return 0;
    }
    case 82:
    case 83:
        return table->get((int)x[0]) ? 0 : -9;
    case 33:
    case 34:
    case 35:
    case 36:
    case 37:
    case 38:
    case 276:
    case 45:
    case 46:
    case 47:
    case 52:
    case 53:
    case 54:
    case 55:
    case 279:
    case 17:
    case 23:
    case 24:
    case 25:
    case 29:
    case 48:
    case 436:
    case 437:
    case 439:
    case 49:
    case 50:
    case 56:
    case 57:
    case 61:
    case 62:
    case 63:
    case 64:
    case 65:
    case 66:
    case 67:
    case 68:
    case 78:
    case 79:
    case 80:
    case 88:
    case 291:
        return filesCall();
    case 214:
    case 215:
    case 216:
    case 222:
    case 226:
    case 227:
    case 233:
        return memoryCall();
    case 93:
    case 94:
        terminate(((int)x[0] & 255) << 8, x[8] == 94);
        return 0;
    case 96:
        clearTid = x[0];
        return tid;
    case 98:
        return futexCall();
    case 102:
    case 103:
    case 107:
    case 108:
    case 109:
    case 110:
    case 111:
        return timerCall();
    case 101:
    case 112:
    case 113:
    case 114:
    case 115:
    case 169:
    case 170:
        return timeCall();
    case 122:
    case 123: {
        auto it = kernel->tasks.find(x[0] ? (int)x[0] : tid);
        if (it == kernel->tasks.end() || it->second->exited)
            return -3;
        auto t = it->second.get();
        if (x[8] == 122) {
            if (uid != t->uid && uid && !(capabilities[0] & (1u << 23)))
                return -1;
            u64 allowed = 0;
            if (!transfer(x[2], &allowed, std::min<u64>(x[1], 8), false, Read))
                return -14;
            allowed &= Processor::online;
            if (!allowed)
                return -22;
            t->affinity = allowed;
            return 0;
        }
        if (x[1] < 8 || (x[1] & 7))
            return -22;
        put(x[2], &t->affinity, 8);
        return 8;
    }
    case 118:
    case 119:
    case 120:
    case 121:
    case 127:
    case 140:
    case 141:
    case 274:
    case 275:
        return schedulingCall();
    case 124:
        yieldReason = Yield::Voluntary;
        return 0;
    case 125:
    case 126:
        if (x[0] > 6 || x[0] == 4)
            return -22;
        if (x[0] != 1 && x[0] != 2)
            return 0;
        return x[8] == 125 ? 99 : 1;
    case 168: {
        u32 core = processor(), node = 0;
        if (x[0])
            put(x[0], &core, 4);
        if (x[1])
            put(x[1], &node, 4);
        return 0;
    }
    case 179: {
        u64 info[14] = {now() / 1000000000ull};
        info[4] = Kernel::memoryKiB;
        info[5] = kernel->freeKiB();
        info[6] = (Scratch::memorySize - *scratch->available) / 1024;
        info[10] = kernel->tasks.size();
        info[13] = 1024;
        put(x[0], info, sizeof info);
        return 0;
    }
    case 154: {
        auto t = x[0] ? kernel->find((int)x[0]) : this;
        if (!t)
            return -3;
        t->group->pgid = x[1] ? (int)x[1] : t->pid;
        return 0;
    }
    case 155:
    case 156: {
        auto t = x[0] ? kernel->find((int)x[0]) : this;
        if (!t)
            return -3;
        return x[8] == 155 ? t->group->pgid : t->group->sid;
    }
    case 157:
        group->sid = group->pgid = pid;
        return pid;
    case 172:
        return pid;
    case 173:
        return group->parent;
    case 174:
    case 175:
        return uid;
    case 176:
    case 177:
        return gid;
    case 178:
        return tid;
    case 434:
        if ((int)x[0] <= 0 || (x[1] & ~0x800ull))
            return -22;
        if (!kernel->find((int)x[0]) && !group->children.contains((int)x[0]))
            return -3;
        return openPidFD((int)x[0], (int)x[1]);
    case 220:
    case 435:
        return cloneTask();
    case 221:
    case 260:
    case 95:
        return processCall();
    case 129:
    case 130:
    case 131:
    case 132:
    case 133:
    case 134:
    case 135:
    case 136:
    case 137:
    case 138:
    case 240:
    case 424:
        return signalCall();
    case 142:
        throw std::runtime_error("鸿蒙请求重启，当前进程已停止。");
    case 90:
    case 91:
    case 143:
    case 144:
    case 145:
    case 146:
    case 147:
    case 148:
    case 149:
    case 150:
    case 151:
    case 152:
    case 158:
    case 159:
    case 160:
    case 161:
    case 162:
    case 167:
    case 219:
        return identityCall();
    case 283: {
        // Guest threads switch on the same host thread. All other execution
        // slices already end before this syscall and resume after the fence.
        constexpr int global = 1, expedited = 8, registerPrivate = 16;
        if (x[1])
            return -22;
        switch (x[0]) {
        case 0:
            return global | expedited | registerPrivate;
        case registerPrivate:
            vm->privateBarrier = true;
            return 0;
        case expedited:
            if (!vm->privateBarrier)
                return -1;
            [[fallthrough]];
        case global:
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return 0;
        default:
            return -22;
        }
    }
    case 198:
    case 199:
    case 200:
    case 201:
    case 202:
    case 203:
    case 204:
    case 205:
    case 206:
    case 207:
    case 208:
    case 209:
    case 210:
    case 211:
    case 212:
    case 242:
    case 243:
    case 269:
    case 59:
        return socketCall();
    case 19:
    case 20:
    case 21:
    case 22:
    case 72:
    case 73:
    case 74:
    case 85:
    case 86:
    case 87:
    case 441:
        return eventCall();
    case 280:
        return interfaceStats();
    case 166:
        return std::exchange(mask, (u32)x[0] & 0777);
    case 60:
        return quotaCall();
    case 43:
    case 44: {
        auto descriptor = table->get((int)x[0]);
        if (x[8] == 44 && !descriptor)
            return -9;
        auto f = x[8] == 44 ? descriptor->file : openFile(resolve(-100, x[0], true));
        u64 magic = f.path.starts_with("/sys/fs/selinux") ? 0xf97cff8c
                    : f.path.starts_with("@bpf")          ? 0xcafe4a11
                    : f.path.starts_with("/proc")         ? 0x9fa0
                    : f.path.starts_with("/sys")          ? 0x62656572
                    : scratch->nodes.contains(f.path)     ? 0x01021994
                                                          : 0xe0f5e1e2;
        u64 statfs[15] = {magic, 4096};
        statfs[8] = 255;
        statfs[9] = 4096;
        bool data = Scratch::onDisk(f.path);
        statfs[2] = (data ? Scratch::diskSize : Scratch::memorySize) / pageSize;
        statfs[3] = statfs[4] = *(data ? scratch->dataFree : scratch->available) / pageSize;
        statfs[5] = 65536;
        statfs[6] = statfs[5] - std::min<u64>(statfs[5], scratch->nodes.size());
        statfs[10] = magic == 0xe0f5e1e2 ? 1 : 0;
        put(x[1], statfs, sizeof statfs);
        return 0;
    }
    case 99:
        if (x[1] != 24)
            return -22;
        robustList = x[0];
        return 0;
    case 100: {
        auto it = kernel->tasks.find(x[0] ? (int)x[0] : tid);
        if (it == kernel->tasks.end())
            return -3;
        auto &target = *it->second;
        if (uid && target.pid != pid && (uid != target.uid || !target.group->dumpable))
            return -1;
        u64 size = 24;
        put(x[2], &size, 8);
        put(x[1], &target.robustList, 8);
        return 0;
    }
    case 277:
        return configureFilter(x[0], x[1], x[2]);
    case 153:
    case 163:
    case 164:
    case 165:
    case 261:
        return resourceCall();
    case 278: {
        File::Bytes b(std::min<u64>(x[1], 1 << 20));
        arc4random_buf(b.data(), b.size());
        put(x[0], b.data(), b.size());
        return b.size();
    }
    default:
        if (unhandled.size() < 64 && unhandled.insert(x[8]).second)
            log("[未实现的系统调用 " + std::to_string(x[8]) + "]\n");
        return -38;
    }
}

s64 Process::processCall() {
    auto x = cpu.x;
    if (x[8] == 260 || x[8] == 95) {
        bool byId = x[8] == 95;
        int wanted = byId ? (x[0] == 1 ? (int)x[1] : -1) : (int)x[0];
        int options = (int)x[byId ? 3 : 2];
        if (byId && (x[0] > 3 || !(options & 14) || (x[0] == 1 && wanted <= 0) ||
                     (x[0] == 2 && (int)x[1] < 0)))
            return -22;
        if (options & ~(0xe0000000u | (byId ? 0x0100000fu : 0xbu)))
            return -22;
        bool nonblocking = false;
        if (byId && x[0] == 3) {
            auto d = table->get((int)x[1]);
            if (!d || !d->observedPid)
                return -9;
            wanted = d->observedPid;
            nonblocking = d->flags & 0x800;
        }
        auto &children = group->children;
        s64 pgid = byId ? (x[0] == 2 ? (x[1] ? (int)x[1] : group->pgid) : 0)
                        : wanted == 0 ? group->pgid : wanted < -1 ? -(s64)wanted : 0;
        auto it = wanted > 0 ? children.find(wanted)
                             : std::find_if(children.begin(), children.end(), [&](const auto &entry) {
                                   return !pgid || entry.second.pgid == pgid;
                               });
        if (it == children.end() || (byId && !(options & 4))) {
            for (auto &[_, task] : kernel->tasks) {
                if (task->group->parent == pid && (wanted <= 0 || wanted == task->pid) &&
                    (!pgid || pgid == task->group->pgid)) {
                    if (nonblocking && !(options & 1))
                        return -11;
                    if (!(options & 1))
                        return suspend(Wait::Child);
                    if (byId && x[2]) {
                        int info[32]{};
                        put(x[2], info, sizeof info);
                    }
                    return 0;
                }
            }
            return -10;
        }
        int id = it->first, status = it->second.code;
        if (byId && x[2]) {
            int info[32]{};
            auto child = SignalInfo::child(17, id, it->second.uid, status);
            memcpy(info, &child, sizeof child);
            put(x[2], info, sizeof info);
        } else if (!byId && x[1])
            put(x[1], &status, 4);
        if (auto usage = x[byId ? 4 : 3])
            putUsage(usage, it->second.cpuTime, it->second.maxRSS);
        if (!(byId && (options & 0x01000000))) {
            group->childrenTime += it->second.cpuTime;
            group->childrenRSS = std::max(group->childrenRSS, it->second.maxRSS);
            children.erase(it);
            ++kernel->exitActivity->revision;
        }
        return byId ? 0 : id;
    }
    auto path = resolve(-100, x[0]);
    auto file = openFile(path);
    std::vector<std::string> args;
    for (u64 a = x[1]; a; a += 8) {
        auto ptr = get<u64>(a);
        if (!ptr)
            break;
        if (args.size() >= 256)
            return -7;
        args.push_back(stringAt(ptr));
    }
    if (args.empty())
        args.push_back(path);
    // Resolve #! inside the guest mount namespace before committing execve.
    // Keep the bytes pinned for loadELF and preserve the original script path.
    std::shared_ptr<Storage> image;
    for (int depth = 0;; ++depth) {
        if (!S_ISREG(file.mode) || !(file.mode & 0111))
            return -13;
        image = scratch->contents(file);
        auto count = std::min<size_t>(image->length, 256);
        std::string_view header((const char *)image->bytes.data(0, count), count);
        if (header.starts_with("\177ELF"))
            break;
        if (!header.starts_with("#!"))
            return -8;
        if (depth == 5)
            return -40;
        auto line = header.substr(2);
        auto end = line.find_first_of("\n\0", 0, 2);
        if (end == line.npos && image->length >= 256)
            return -8;
        line = line.substr(0, end);
        auto begin = line.find_first_not_of(" \t");
        if (begin == line.npos)
            return -8;
        line = line.substr(begin, line.find_last_not_of(" \t") - begin + 1);
        auto separator = line.find_first_of(" \t");
        std::string interpreter(line.substr(0, separator));
        args[0] = path;
        if (separator != line.npos)
            args.insert(args.begin(), std::string(line.substr(line.find_first_not_of(" \t", separator))));
        args.insert(args.begin(), interpreter);
        if (interpreter.front() != '/')
            interpreter = directories->cwd + "/" + interpreter;
        path = translate(interpreter, true);
        file = openFile(path);
    }
    std::vector<std::string> env;
    for (u64 a = x[2]; a; a += 8) {
        auto ptr = get<u64>(a);
        if (!ptr)
            break;
        if (env.size() >= 4096)
            return -7;
        env.push_back(stringAt(ptr));
    }
    if (auto parent = kernel->find(group->parent); parent && parent->vforkChild == pid)
        parent->vforkChild = 0;
    for (auto &[id, task] : kernel->tasks)
        if (id != tid && task->pid == pid)
            task->terminate(0, false);
    releaseMutexes();
    auto count = cpu.icount;
    vm = std::make_shared<AddressSpace>(vm->residentKiB);
    table = std::make_shared<DescriptorTable>(*table);
    while (!table->closeOnExec.empty())
        closeFile(*table->closeOnExec.begin());
    group->actions = std::make_shared<std::array<Action, 65>>(*group->actions);
    std::erase_if(group->timers, [](auto &item) { return item.first >= 0; });
    group->timerSignals.clear();
    for (auto &action : *group->actions)
        if (action.handler != 1)
            action = {};
    clearTid = 0;
    threadRing = group->processRing = 0;
    signalStack = {};
    graphicsContext = 0;
    binderPriority = {};
    group->resetUI();
    if (!execLabel.empty())
        label = std::exchange(execLabel, {});
    socketLabel.clear();
    fileLabel.clear();
    interrupted.reset();
    cpu = {};
    cpu.m = this;
    cpu.icount = count;
    cpu.cntfrq = 1000000000;
    sysreg_init(&cpu);
    startImage(path, args, env, false);
    return 0;
}
