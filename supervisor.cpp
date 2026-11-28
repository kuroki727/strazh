#include "control_socket.h"
#include "power_control.h"
#include <dirent.h>
#include <deque>
#include <map>
#include <memory>
#include <cstdlib>
#include <sstream>

namespace {
using namespace strazh;

constexpr long long kShutdownGraceMs = 5000;
constexpr long long kKillGraceMs = 1000;
constexpr long long kOrderedShutdownMs = 24000;
constexpr long long kExecTimeoutMs = 30000;
constexpr unsigned kFailureLimit = 5;

struct ServiceState {
    std::string name;
    std::string directory;
    std::vector<std::string> after;
    pid_t pid = 0; // process group ID; retained until leader reaped AND group gone
    Fd exec_error;
    long long start_time_ms = 0;
    long long next_start_ms = 0;
    long long backoff_ms = 0;
    long long stop_deadline_ms = 0;
    unsigned failures = 0;
    bool critical = false;
    bool disabled = false;
    bool manual_action = false;
    bool stopping = false;
    bool reaped = false;
    bool exec_ok = false;
    bool kill_sent = false;
};

std::vector<std::string> read_after_file(const std::string &path) {
    std::vector<std::string> deps;
    Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (fd.get() < 0) {
        if (errno == ENOENT)
            return deps;
        throw std::runtime_error("cannot open " + path);
    }
    constexpr size_t limit = 65536;
    struct stat st {};
    if (fstat(fd.get(), &st) < 0)
        throw std::runtime_error("cannot inspect " + path);
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > static_cast<off_t>(limit))
        throw std::runtime_error("after must be a regular file of at most 64 KiB");
    std::string content;
    content.reserve(static_cast<size_t>(st.st_size));
    char buffer[4096];
    for (;;) {
        const ssize_t n = read(fd.get(), buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            throw std::runtime_error("error reading " + path);
        if (n == 0)
            break;
        if (content.size() + static_cast<size_t>(n) > limit)
            throw std::runtime_error("after file too large");
        content.append(buffer, static_cast<size_t>(n));
    }
    std::istringstream f(std::move(content));
    std::string line;
    while (std::getline(f, line)) {
        size_t start = line.find_first_not_of(" \t\r\n");
        if (start == std::string::npos)
            continue;
        size_t end = line.find_last_not_of(" \t\r\n");
        line = line.substr(start, end - start + 1);
        if (line.empty() || line[0] == '#')
            continue;
        if (!valid_name(line))
            throw std::runtime_error("invalid dependency in " + path);
        deps.push_back(std::move(line));
    }
    std::sort(deps.begin(), deps.end());
    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    return deps;
}

std::vector<ServiceState> discover_services(const std::string &services_dir) {
    std::vector<ServiceState> services;

    DIR *dir = opendir(services_dir.c_str());
    if (dir == nullptr) {
        std::fprintf(stderr, "[supervisor] opendir %s failed: %s\n", services_dir.c_str(),
                     std::strerror(errno));
        throw std::runtime_error("service discovery failed");
    }
    const auto close_directory = [](DIR *d) { closedir(d); };
    std::unique_ptr<DIR, decltype(close_directory)> directory(dir, close_directory);

    dirent *entry;
    for (;;) {
        errno = 0;
        entry = readdir(dir);
        if (!entry) {
            if (errno)
                throw std::runtime_error("readdir failed");
            break;
        }
        std::string name = entry->d_name;
        if (!valid_name(name))
            continue;

        std::string run_path = services_dir + "/" + name + "/run";
        struct stat st {};
        if (stat(run_path.c_str(), &st) < 0) {
            if (errno == ENOENT || errno == ENOTDIR)
                continue;
            throw std::runtime_error("cannot inspect " + run_path);
        }
        if (!S_ISREG(st.st_mode))
            continue;
        if (access(run_path.c_str(), X_OK) != 0) {
            if (errno == EACCES || errno == ENOENT || errno == ENOTDIR)
                continue;
            throw std::runtime_error("cannot check execute permission for " + run_path);
        }

        ServiceState svc;
        svc.name = name;
        svc.directory = services_dir + "/" + name;
        svc.after = read_after_file(svc.directory + "/after");
        if (stat((svc.directory + "/critical").c_str(), &st) == 0) {
            if (!S_ISREG(st.st_mode))
                throw std::runtime_error(svc.name + ": critical must be a regular file");
            svc.critical = true;
        } else if (errno != ENOENT) {
            throw std::runtime_error(svc.name + ": cannot inspect critical marker");
        }
        services.push_back(std::move(svc));
        if (services.size() > 4096)
            throw std::runtime_error("too many services (maximum 4096)");
    }
    std::sort(services.begin(), services.end(),
              [](const auto &a, const auto &b) { return a.name < b.name; });
    return services;
}

std::vector<ServiceState> resolve_order(std::vector<ServiceState> services) {
    std::map<std::string, size_t> name_to_index;
    for (size_t i = 0; i < services.size(); ++i) {
        name_to_index[services[i].name] = i;
    }

    for (const auto &svc : services) {
        for (const auto &dep : svc.after) {
            if (name_to_index.find(dep) == name_to_index.end())
                throw std::runtime_error(svc.name + ": missing dependency " + dep);
        }
    }

    std::vector<std::vector<size_t>> dependents(services.size());
    std::vector<int> indegree(services.size(), 0);
    for (size_t i = 0; i < services.size(); ++i) {
        indegree[i] = static_cast<int>(services[i].after.size());
        for (const auto &dep : services[i].after) {
            dependents[name_to_index[dep]].push_back(i);
        }
    }

    std::deque<size_t> queue;
    for (size_t i = 0; i < services.size(); ++i) {
        if (indegree[i] == 0)
            queue.push_back(i);
    }

    std::vector<size_t> order;
    order.reserve(services.size());
    std::vector<bool> placed(services.size(), false);
    while (!queue.empty()) {
        size_t i = queue.front();
        queue.pop_front();
        order.push_back(i);
        placed[i] = true;
        for (size_t d : dependents[i]) {
            if (--indegree[d] == 0)
                queue.push_back(d);
        }
    }

    if (order.size() < services.size()) {
        std::string names;
        for (size_t i = 0; i < services.size(); ++i)
            if (!placed[i])
                names += " " + services[i].name;
        throw std::runtime_error("dependency cycle (or dependent on cycle):" + names);
    }

    std::vector<ServiceState> sorted;
    sorted.reserve(services.size());
    for (size_t i : order)
        sorted.push_back(std::move(services[i]));
    return sorted;
}

bool dependencies_ready(const ServiceState &svc, const std::vector<ServiceState> &services,
                        const std::map<std::string, size_t> &name_to_index) {
    for (const auto &dep : svc.after) {
        auto it = name_to_index.find(dep);
        if (it == name_to_index.end())
            return false;
        const auto &dependency = services[it->second];
        if (!dependency.pid || !dependency.exec_ok || dependency.reaped || dependency.stopping ||
            dependency.disabled)
            return false;
    }
    return true;
}

void record_failure(ServiceState &svc, long long runtime) {
    if (runtime >= 30000)
        svc.failures = 0;
    ++svc.failures;
    svc.backoff_ms = next_backoff(svc.backoff_ms, runtime);
    svc.next_start_ms = now_ms() + svc.backoff_ms;
    if (svc.failures == kFailureLimit)
        std::fprintf(stderr, "[supervisor] %s exhausted its restart budget\n", svc.name.c_str());
}

bool spawn_service(ServiceState &svc) {
    const std::string run_path = svc.directory + "/run";
    Child child = spawn(run_path.c_str(), nullptr, svc.directory.c_str());
    if (child.pid < 0) {
        std::perror("spawn service");
        record_failure(svc, 0);
        return false;
    }
    svc.pid = child.pid;
    svc.exec_error = std::move(child.exec_error);
    svc.start_time_ms = now_ms();
    svc.reaped = svc.stopping = svc.exec_ok = svc.kill_sent = false;
    std::fprintf(stderr, "[supervisor] started %s pid=%d\n", svc.name.c_str(), svc.pid);
    return true;
}

void request_stop(ServiceState &svc, long long deadline = now_ms() + kShutdownGraceMs) {
    if (!svc.pid || svc.stopping || svc.reaped)
        return;
    svc.stopping = true;
    svc.stop_deadline_ms = deadline;
    signal_child_group(svc.pid, SIGTERM);
}

std::string build_status_report(const std::vector<ServiceState> &services,
                                const std::map<std::string, size_t> &index) {
    std::string out = "OK\n";
    const auto now = now_ms();
    for (const auto &svc : services) {
        out += svc.name + ": ";
        if (svc.pid) {
            out += svc.stopping || svc.reaped ? "stopping" : (svc.exec_ok ? "running" : "starting");
            out += " pid=" + std::to_string(svc.pid);
        } else if (svc.disabled)
            out += "disabled";
        else if (svc.failures >= kFailureLimit)
            out += "failed";
        else if (!dependencies_ready(svc, services, index))
            out += "blocked";
        else
            out += "stopped";
        out += " backoff_ms=" + std::to_string(svc.backoff_ms) + " next_start_in_ms=" +
               std::to_string(
                   svc.failures >= kFailureLimit ? 0 : std::max(0LL, svc.next_start_ms - now)) +
               "\n";
    }
    if (services.empty())
        out += "(no services)\n";
    return out;
}

struct PowerRequest {
    Fd socket = inherited_power_socket();
    bool queued = false;

    std::string send(PowerAction action) {
        if (socket.get() < 0)
            return "ERR system control requires Strazh PID 1\n";
        const char command = static_cast<char>(action);
        if (send_bytes(socket.get(), &command, sizeof(command)) !=
            static_cast<ssize_t>(sizeof(command)))
            return "ERR cannot contact PID 1\n";
        queued = true;
        return "OK\n";
    }
};

std::string handle_command(const std::string &line, std::vector<ServiceState> &services,
                           const std::map<std::string, size_t> &index, bool shutting_down,
                           PowerRequest *power = nullptr) {
    for (char c : line)
        if (static_cast<unsigned char>(c) < 32 && c != '\t')
            return "ERR invalid request bytes\n";
    std::istringstream in(line);
    std::string cmd, name, extra;
    in >> cmd >> name >> extra;
    if (cmd == "status" && name.empty())
        return build_status_report(services, index);
    const auto action = power_action(cmd);
    if (action != PowerAction::none) {
        if (!name.empty())
            return "ERR expected shutdown|poweroff|reboot\n";
        if (shutting_down || (power && power->queued))
            return "ERR shutdown already requested\n";
        return power ? power->send(action) : "ERR system control requires Strazh PID 1\n";
    }
    if ((cmd != "start" && cmd != "stop" && cmd != "restart") || !valid_name(name) ||
        !extra.empty())
        return "ERR expected status or start|stop|restart NAME\n";
    const auto it = index.find(name);
    if (it == index.end())
        return "ERR unknown service\n";
    if (shutting_down || (power && power->queued))
        return "ERR supervisor is shutting down\n";
    auto &svc = services[it->second];
    if (cmd == "stop") {
        svc.disabled = true;
        svc.manual_action = true;
        request_stop(svc);
    } else if (cmd == "restart") {
        svc.disabled = false;
        svc.manual_action = true;
        svc.failures = 0;
        svc.backoff_ms = 0;
        svc.next_start_ms = now_ms();
        request_stop(svc);
    } else if (svc.disabled) {
        svc.disabled = false;
        svc.manual_action = true;
        svc.failures = 0;
        svc.backoff_ms = 0;
        svc.next_start_ms = now_ms();
    }
    // Commands acknowledge desired state. Starting while stopping waits for reap.
    return "OK\n";
}

enum class Reap { children, empty, more };

Reap reap_services(std::vector<ServiceState> &services, std::map<pid_t, size_t> &pids,
                   std::set<pid_t> &term_sent) {
    for (int count = 0; count < kReapBudget; ++count) {
        siginfo_t info{};
        int waited;
        do {
            waited = waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0 && errno == ECHILD)
            return Reap::empty;
        if (waited < 0)
            throw std::runtime_error("waitid failed");
        if (info.si_pid == 0)
            return Reap::children;
        const auto it = pids.find(info.si_pid);
        if (it != pids.end() && !services[it->second].stopping) {
            // The waitable leader still pins its PID during this group signal.
            signal_group(info.si_pid, SIGKILL);
        }
        int status;
        pid_t pid;
        do {
            pid = waitpid(info.si_pid, &status, WNOHANG);
        } while (pid < 0 && errno == EINTR);
        if (pid != info.si_pid)
            throw std::runtime_error("cannot reap waitable child");
        term_sent.erase(pid);
        if (it == pids.end())
            continue;
        auto &svc = services[it->second];
        pids.erase(it);
        svc.reaped = true;
        const auto runtime = svc.exec_ok ? now_ms() - svc.start_time_ms : 0;
        svc.exec_ok = false;
        if (svc.exec_error.get() >= 0)
            exec_result(svc.exec_error);
        if (!svc.stopping) {
            svc.kill_sent = true;
            svc.stop_deadline_ms = now_ms() + kKillGraceMs;
        }
        if (svc.manual_action) {
            svc.manual_action = false;
            svc.backoff_ms = 0;
            svc.next_start_ms = now_ms();
        } else {
            record_failure(svc, runtime);
        }
        std::fprintf(stderr, "[supervisor] exited %s exit_code=%d signal=%d backoff_ms=%lld\n",
                     svc.name.c_str(), WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                     WIFSIGNALED(status) ? WTERMSIG(status) : 0, svc.backoff_ms);
    }
    return Reap::more;
}

void kill_service_group(const ServiceState &svc) {
    if (!svc.pid)
        return;
    if (!svc.reaped) {
        signal_child_group(svc.pid, SIGKILL);
        return;
    }
    // A waitable adopted member keeps the group identifiable after leader exit.
    // Never send a signal based only on an old numeric group ID.
    for (pid_t child : children()) {
        if (getpgid(child) == svc.pid) {
            signal_group(svc.pid, SIGKILL);
            return;
        }
    }
}

long long update_services(std::vector<ServiceState> &services) {
    long long deadline = kNoDeadline;
    for (auto &svc : services) {
        if (!svc.pid)
            continue;
        if (!svc.reaped && svc.exec_error.get() >= 0) {
            const int state = exec_result(svc.exec_error);
            svc.exec_ok = state == 1;
            const auto exec_deadline = svc.start_time_ms + kExecTimeoutMs;
            if (svc.exec_ok)
                svc.start_time_ms = now_ms();
            if (!svc.stopping && (state < 0 || (state == 0 && now_ms() >= exec_deadline))) {
                if (state == 0)
                    std::fprintf(stderr, "[supervisor] %s exec timeout\n", svc.name.c_str());
                svc.stopping = svc.kill_sent = true;
                kill_service_group(svc);
                svc.stop_deadline_ms = now_ms() + kKillGraceMs;
            } else if (!svc.stopping && state == 0) {
                deadline = std::min(deadline, exec_deadline);
            }
        }
        if (svc.reaped && !group_exists(svc.pid)) {
            svc.pid = 0;
            svc.stopping = false;
        } else if (svc.stopping || svc.reaped) {
            if (now_ms() >= svc.stop_deadline_ms) {
                if (svc.kill_sent)
                    throw std::runtime_error(svc.name + ": process group survived SIGKILL");
                kill_service_group(svc);
                svc.kill_sent = true;
                svc.stop_deadline_ms = now_ms() + kKillGraceMs;
            }
            deadline = std::min(deadline, svc.stop_deadline_ms);
        }
    }
    return deadline;
}

long long start_services(std::vector<ServiceState> &services,
                         const std::map<std::string, size_t> &index, std::map<pid_t, size_t> &pids,
                         int epfd = -1) {
    long long deadline = kNoDeadline;
    for (size_t i = 0; i < services.size(); ++i) {
        auto &svc = services[i];
        if (svc.pid && svc.stopping)
            deadline = std::min(deadline, svc.stop_deadline_ms);
        if (svc.pid || svc.disabled || svc.failures >= kFailureLimit ||
            !dependencies_ready(svc, services, index))
            continue;
        if (now_ms() >= svc.next_start_ms) {
            svc.manual_action = false;
            if (spawn_service(svc)) {
                pids[svc.pid] = i;
                if (epfd >= 0)
                    watch_exec(epfd, svc.exec_error);
                deadline = std::min(deadline, svc.start_time_ms + kExecTimeoutMs);
                continue;
            }
        }
        if (svc.failures < kFailureLimit)
            deadline = std::min(deadline, svc.next_start_ms);
        else if (svc.critical)
            break;
    }
    return deadline;
}

int run(int argc, char **argv) {
    if (argc > 3)
        throw std::runtime_error("usage: supervisor [SERVICES [SOCKET]]");
    const std::string services_dir =
        std::filesystem::canonical(argc > 1 ? argv[1] : "/etc/sv").string();
    const char *env = std::getenv("STRAZH_SOCKET");
    const std::string socket_path =
        argc > 2 ? argv[2] : (env ? env : "/run/strazh/supervisor.sock");
    Fd directory_lock(open(services_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory_lock.get() < 0 || flock(directory_lock.get(), LOCK_EX | LOCK_NB) < 0)
        throw std::runtime_error("services directory is already supervised or inaccessible");
    PowerRequest power;
    auto services = resolve_order(discover_services(services_dir));
    ChildReaper cleanup;
    struct GroupCleanup {
        std::vector<ServiceState> &services;
        ~GroupCleanup() {
            for (const auto &svc : services) {
                try {
                    kill_service_group(svc);
                } catch (...) {
                    // ChildReaper still attempts cleanup of adopted children.
                }
            }
        }
    } group_cleanup{services};
    std::map<std::string, size_t> index;
    for (size_t i = 0; i < services.size(); ++i)
        index[services[i].name] = i;
    std::map<pid_t, size_t> pids;
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) < 0)
        throw std::runtime_error("subreaper setup failed");
    Fd sfd(setup_signalfd());
    Fd epfd(epoll_create1(EPOLL_CLOEXEC));
    ControlSocket listener(socket_path);
    if (sfd.get() < 0 || epfd.get() < 0 || !epoll_add(epfd.get(), sfd.get()) ||
        !epoll_add(epfd.get(), listener.get()))
        throw std::runtime_error("event setup failed");
    // Confirm procfs is available before starting anything.
    children();
    std::map<int, Client> clients;
    bool shutting_down = false, killed = false;
    int result = 0;
    long long shutdown_deadline = 0;
    long long orphan_term_deadline = 0;
    std::vector<bool> waiting_for_dependents;
    long long accept_resume_ms = 0;
    std::set<pid_t> term_sent;
    auto shutdown = [&] {
        if (shutting_down)
            return;
        shutting_down = true;
        const auto now = now_ms();
        shutdown_deadline = now + kOrderedShutdownMs;
        orphan_term_deadline = now + kShutdownGraceMs;
        waiting_for_dependents.resize(services.size());
        for (auto it = services.rbegin(); it != services.rend(); ++it) {
            if (it->pid && !it->reaped)
                it->manual_action = true;
        }
    };
    auto check_critical = [&] {
        for (const auto &svc : services) {
            if (svc.critical && svc.failures >= kFailureLimit) {
                if (!result)
                    std::fprintf(stderr, "[supervisor] critical service failed: %s\n",
                                 svc.name.c_str());
                result = 1;
                shutdown();
                break;
            }
        }
    };

    long long deadline = now_ms(); // Prime the first service starts.
    for (;;) {
        if (accept_resume_ms && now_ms() >= accept_resume_ms) {
            accept_resume_ms = 0;
            if (!epoll_add(epfd.get(), listener.get())) {
                result = 1;
                shutdown();
            }
        }
        epoll_event events[32];
        const int n = epoll_wait(epfd.get(), events, 32, wait_timeout(deadline));
        if (n < 0 && errno != EINTR)
            throw std::runtime_error("epoll_wait failed");
        // Drain signals before commands or timers. Reap regardless of coalesced
        // SIGCHLD notifications; a signal does not correspond to exactly one child.
        signalfd_siginfo si{};
        for (int budget = 0; budget < 64; ++budget) {
            const ssize_t r = read(sfd.get(), &si, sizeof(si));
            if (r < 0 && errno == EINTR) {
                --budget;
                continue;
            }
            if (r < 0 && errno == EAGAIN)
                break;
            if (r != static_cast<ssize_t>(sizeof(si))) {
                result = 1;
                shutdown();
                break;
            }
            if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)
                shutdown();
        }
        const auto reaped = reap_services(services, pids, term_sent);
        check_critical();
        deadline = update_services(services);
        if (reaped == Reap::more)
            deadline = now_ms();

        for (int i = 0; i < n; ++i) {
            const int fd = events[i].data.fd;
            if (fd == listener.get()) {
                for (int budget = 0; budget < 16; ++budget) {
                    Fd incoming(accept4(fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
                    if (incoming.get() < 0) {
                        if (errno == EINTR) {
                            --budget;
                            continue;
                        }
                        if (errno != EAGAIN && errno != EWOULDBLOCK) {
                            std::perror("accept4");
                            // A readable listener plus EMFILE would otherwise
                            // make epoll return immediately in a tight loop.
                            epoll_ctl(epfd.get(), EPOLL_CTL_DEL, fd, nullptr);
                            accept_resume_ms = now_ms() + 250;
                        }
                        break;
                    }
                    ucred peer{};
                    socklen_t length = sizeof(peer);
                    if (clients.size() >= 64 ||
                        getsockopt(incoming.get(), SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0 ||
                        (peer.uid != geteuid() && peer.uid != 0))
                        continue;
                    const int key = incoming.get();
                    if (!epoll_add(epfd.get(), key, EPOLLIN | EPOLLRDHUP))
                        continue;
                    clients.emplace(
                        key, Client{std::move(incoming), {}, {}, 0, now_ms() + kClientTimeoutMs});
                }
                continue;
            }
            const auto it = clients.find(fd);
            if (it == clients.end())
                continue;
            auto &client = it->second;
            bool close_client = now_ms() >= client.deadline || (events[i].events & EPOLLERR) != 0;
            if (!close_client) {
                close_client = !pump_client(client, [&](const std::string &line) {
                    return handle_command(line, services, index, shutting_down, &power);
                });
                if (!close_client && !client.output.empty()) {
                    epoll_event ev{};
                    ev.events = EPOLLOUT;
                    ev.data.fd = fd;
                    if (epoll_ctl(epfd.get(), EPOLL_CTL_MOD, fd, &ev) < 0)
                        close_client = true;
                }
            }
            if (close_client) {
                epoll_ctl(epfd.get(), EPOLL_CTL_DEL, fd, nullptr);
                clients.erase(it);
            }
        }
        for (auto it = clients.begin(); it != clients.end();) {
            if (now_ms() >= it->second.deadline) {
                epoll_ctl(epfd.get(), EPOLL_CTL_DEL, it->first, nullptr);
                it = clients.erase(it);
            } else {
                deadline = std::min(deadline, it->second.deadline);
                ++it;
            }
        }
        if (accept_resume_ms)
            deadline = std::min(deadline, accept_resume_ms);
        if (!shutting_down && !power.queued) {
            deadline = std::min(deadline, start_services(services, index, pids, epfd.get()));
            check_critical();
        }
        // Deadlines are checked on every turn, even with constant client traffic.
        if (shutting_down) {
            if (pids.empty() && reaped == Reap::empty)
                return result;
            const auto now = now_ms();
            if (now >= shutdown_deadline + kKillGraceMs) {
                std::fprintf(stderr, "[supervisor] shutdown deadline exceeded\n");
                return 1;
            }
            const auto release_waiters = shutdown_deadline - kShutdownGraceMs;
            std::fill(waiting_for_dependents.begin(), waiting_for_dependents.end(), false);
            for (size_t i = services.size(); i-- > 0;) {
                auto &svc = services[i];
                if (!waiting_for_dependents[i] || now >= release_waiters)
                    request_stop(svc, std::min(now + kShutdownGraceMs, shutdown_deadline));
                if (svc.stopping)
                    deadline = std::min(deadline, svc.stop_deadline_ms);
                if (svc.pid || waiting_for_dependents[i])
                    for (const auto &dependency : svc.after)
                        waiting_for_dependents[index.at(dependency)] = true;
            }

            if (!killed && now >= orphan_term_deadline) {
                killed = true;
                term_sent.clear();
            }
            for (pid_t child : children()) {
                const pid_t group = getpgid(child);
                const bool managed =
                    pids.count(child) || (group > 0 && std::any_of(services.begin(), services.end(),
                                                                   [group](const auto &svc) {
                                                                       return svc.pid == group;
                                                                   }));
                if (!managed && term_sent.insert(child).second)
                    signal_pid(child, killed ? SIGKILL : SIGTERM);
            }
            deadline =
                std::min({deadline, shutdown_deadline + kKillGraceMs, now + kAdoptionCheckMs});
        }
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[supervisor] fatal: %s\n", e.what());
        return 1;
    }
}
