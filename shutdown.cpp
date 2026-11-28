#include "shutdown.h"

#include <linux/stat.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <map>
#include <sstream>

namespace strazh {
namespace {

struct Mount {
    unsigned long long parent = 0;
    std::string path, type;
    size_t children = 0;
};

std::string decode_path(const std::string &field) {
    std::string path;
    for (size_t i = 0; i < field.size(); ++i) {
        if (field[i] != '\\') {
            path += field[i];
            continue;
        }
        if (i + 3 >= field.size() || field.find_first_not_of("01234567", i + 1) < i + 4)
            throw std::runtime_error("invalid path escape in mountinfo");
        const int value = (field[i + 1] - '0') * 64 + (field[i + 2] - '0') * 8 + field[i + 3] - '0';
        if (value == 0 || value > 255)
            throw std::runtime_error("invalid path byte in mountinfo");
        path += static_cast<char>(value);
        i += 3;
    }
    if (path.empty() || path.front() != '/')
        throw std::runtime_error("invalid mount point in mountinfo");
    return path;
}

std::map<unsigned long long, Mount> mounts() {
    std::ifstream info("/proc/self/mountinfo");
    if (!info)
        throw std::runtime_error("cannot open mountinfo");
    std::map<unsigned long long, Mount> result;
    std::string line;
    while (std::getline(info, line)) {
        std::istringstream fields(line);
        unsigned long long id = 0;
        Mount entry;
        std::string device, root, path;
        const auto separator = line.find(" - ");
        if (!(fields >> id >> entry.parent >> device >> root >> path) ||
            separator == std::string::npos)
            throw std::runtime_error("invalid mountinfo entry");
        std::istringstream details(line.substr(separator + 3));
        if (!(details >> entry.type))
            throw std::runtime_error("missing mountinfo filesystem type");
        entry.path = decode_path(path);
        if (!result.emplace(id, std::move(entry)).second)
            throw std::runtime_error("duplicate mount ID");
    }
    if (info.bad() || result.empty())
        throw std::runtime_error("cannot read mountinfo");
    for (const auto &[id, entry] : result) {
        auto parent = result.find(entry.parent);
        if (parent != result.end() && parent->first != id)
            ++parent->second.children;
    }
    return result;
}

unsigned long long mount_id(const std::string &path) {
    struct statx info {};
    if (statx(AT_FDCWD, path.c_str(), AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW, STATX_MNT_ID, &info) <
            0 ||
        !(info.stx_mask & STATX_MNT_ID))
        return 0;
    return info.stx_mnt_id;
}

void sync_mount(const std::string &path) {
    Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (fd.get() < 0 || syncfs(fd.get()) < 0) {
        std::perror(path.c_str());
        throw std::runtime_error("filesystem sync failed");
    }
}

void prepare_filesystems() {
    if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) < 0) {
        std::perror("make mounts private");
        throw std::runtime_error("cannot isolate unmount propagation");
    }
    sync();
    auto pending = mounts();
    const auto root = pending.find(mount_id("/"));
    if (root == pending.end())
        throw std::runtime_error("visible root missing from mountinfo");

    // Keep the early-boot root and any underlying root mount attached. A
    // snapshot allows /proc itself to be unmounted without losing the graph.
    size_t remaining = static_cast<size_t>(std::count_if(
        pending.begin(), pending.end(), [](const auto &item) { return item.second.path != "/"; }));
    while (remaining) {
        bool progress = false;
        for (auto it = pending.begin(); it != pending.end();) {
            const auto &[id, entry] = *it;
            if (entry.path == "/" || entry.children || mount_id(entry.path) != id) {
                ++it;
                continue;
            }
            sync_mount(entry.path);
            if (umount2(entry.path.c_str(), 0) < 0) {
                std::perror(entry.path.c_str());
                throw std::runtime_error("filesystem unmount failed");
            }
            std::fprintf(stderr, "[myinit] unmounted %s\n", entry.path.c_str());
            const auto parent = pending.find(entry.parent);
            if (parent != pending.end())
                --parent->second.children;
            it = pending.erase(it);
            --remaining;
            progress = true;
        }
        if (!progress)
            throw std::runtime_error("cannot safely reach remaining mounts");
    }

    sync_mount("/");
    const auto &type = root->second.type;
    if (type != "rootfs" && type != "ramfs" && type != "tmpfs") {
        struct statvfs fs {};
        if (statvfs("/", &fs) < 0)
            throw std::runtime_error("cannot inspect root mount flags");
        unsigned long flags = MS_REMOUNT | MS_RDONLY;
        for (const auto &[from, to] :
             {std::pair{ST_NOSUID, MS_NOSUID}, std::pair{ST_NODEV, MS_NODEV},
              std::pair{ST_NOEXEC, MS_NOEXEC}, std::pair{ST_SYNCHRONOUS, MS_SYNCHRONOUS},
              std::pair{ST_MANDLOCK, MS_MANDLOCK}, std::pair{ST_NOATIME, MS_NOATIME},
              std::pair{ST_NODIRATIME, MS_NODIRATIME}, std::pair{ST_RELATIME, MS_RELATIME}}) {
            if (fs.f_flag & static_cast<unsigned long>(from))
                flags |= static_cast<unsigned long>(to);
        }
        if (!(fs.f_flag & ST_RDONLY) && mount(nullptr, "/", nullptr, flags, nullptr) < 0) {
            std::perror("remount root read-only");
            throw std::runtime_error("root remount failed");
        }
    }
    sync();
}

} // namespace

int complete_power_action(PowerAction action) {
    if (getpid() != 1 || geteuid() != 0 || action == PowerAction::none)
        return 1;
    char proc_pid[2];
    if (readlink("/proc/self", proc_pid, sizeof(proc_pid)) != 1 || proc_pid[0] != '1') {
        std::fprintf(stderr, "[myinit] filesystem shutdown requires the PID 1 procfs view\n");
        return 1;
    }
    Fd signals(setup_signalfd());
    if (signals.get() < 0)
        return 1;
    const pid_t worker = fork();
    if (worker < 0) {
        std::perror("fork filesystem shutdown");
        return 1;
    }
    if (worker == 0) {
        try {
            prepare_filesystems();
            _exit(0);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[myinit] filesystem shutdown failed: %s\n", e.what());
            _exit(1);
        }
    }

    const long long deadline = now_ms() + 30000;
    for (;;) {
        int status = 0;
        const pid_t child = waitpid(worker, &status, WNOHANG);
        if (child == worker) {
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                return 1;
            break;
        }
        if (child < 0 && errno != EINTR)
            return 1;
        pollfd event{signals.get(), POLLIN, 0};
        const int ready = poll(&event, 1, wait_timeout(deadline));
        if (ready > 0 && (event.revents & POLLIN) && now_ms() < deadline) {
            signalfd_siginfo info{};
            if (read(signals.get(), &info, sizeof(info)) >= 0 || errno == EAGAIN || errno == EINTR)
                continue;
        }
        if (ready < 0 && errno == EINTR && now_ms() < deadline)
            continue;
        signal_pid(worker, SIGKILL);
        std::fprintf(stderr, "[myinit] filesystem shutdown interrupted or timed out\n");
        return 1;
    }

    const bool restarting = action == PowerAction::reboot;
    std::fprintf(stderr, "[myinit] filesystems clean; requesting %s\n",
                 restarting ? "reboot" : "poweroff");
    if (reboot(restarting ? RB_AUTOBOOT : RB_POWER_OFF) < 0)
        std::perror("reboot syscall");
    return 1;
}

} // namespace strazh
