// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

#include "daemon_server.h"
#include "namespace_manager.h"
#include "nsmount_config.h"

namespace {

constexpr const char* kVersion = "0.2.0";

void PrintUsage(const char* program) {
    std::printf(
        "Usage: %s [--data-root PATH] [--socket NAME] [--log-file PATH] "
        "[--version] [--help]\n"
        "\n"
        "  --data-root PATH  configuration root (default: %s)\n"
        "  --socket NAME     abstract Unix socket name (default: %s)\n"
        "  --log-file PATH   daemon log path (default: <data-root>/daemon.log)\n"
        "  --version         print version and exit\n"
        "  --help            print this help and exit\n",
        program, nsmount::kDefaultDataRoot, nsmount::kDefaultSocketName);
}

bool ValidateRootOwnedRegular(int fd, const char* what, std::string& error) {
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        error = std::string(what) + ": fstat failed: " + strerror(errno);
        return false;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        error = std::string(what) + " is not a root-owned regular file";
        return false;
    }
    return true;
}

bool AcquireSingleInstanceLock(const std::string& path, int& lock_fd,
                               std::string& error) {
    lock_fd = open(path.c_str(),
                   O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0) {
        error = "open lock file " + path + ": " + strerror(errno);
        return false;
    }
    if (!ValidateRootOwnedRegular(lock_fd, "daemon lock", error)) {
        close(lock_fd);
        lock_fd = -1;
        return false;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            error = "another nsmount-daemon instance is already running";
        } else {
            error = "flock daemon lock: " + std::string(strerror(errno));
        }
        close(lock_fd);
        lock_fd = -1;
        return false;
    }
    return true;
}

bool RedirectOutputToLog(const std::string& path, std::string& error) {
    const int log_fd = open(path.c_str(),
                            O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (log_fd < 0) {
        error = "open log file " + path + ": " + strerror(errno);
        return false;
    }
    if (!ValidateRootOwnedRegular(log_fd, "daemon log", error)) {
        close(log_fd);
        return false;
    }
    if (dup2(log_fd, STDOUT_FILENO) < 0 || dup2(log_fd, STDERR_FILENO) < 0) {
        error = "redirect daemon output: " + std::string(strerror(errno));
        close(log_fd);
        return false;
    }
    close(log_fd);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    nsmount::NamespaceManagerConfig manager_config;
    nsmount::DaemonServerConfig server_config;
    std::string log_path;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--version") {
            std::printf("nsmount-daemon %s\n", kVersion);
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            return 0;
        }
        if (arg == "--data-root" || arg == "--socket" || arg == "--log-file") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "nsmount-daemon: missing value for %s\n", arg.c_str());
                return 2;
            }
            const std::string value = argv[++i];
            if (arg == "--data-root") {
                if (!nsmount::IsSafeAbsolutePath(value)) {
                    std::fprintf(stderr, "nsmount-daemon: invalid --data-root path\n");
                    return 2;
                }
                manager_config.data_root = value;
            } else if (arg == "--log-file") {
                if (!nsmount::IsSafeAbsolutePath(value)) {
                    std::fprintf(stderr, "nsmount-daemon: invalid --log-file path\n");
                    return 2;
                }
                log_path = value;
            } else {
                if (value.empty() || value.size() > 100) {
                    std::fprintf(stderr, "nsmount-daemon: invalid --socket name\n");
                    return 2;
                }
                server_config.socket_name = value;
            }
            continue;
        }
        std::fprintf(stderr, "nsmount-daemon: unknown argument: %s\n", arg.c_str());
        PrintUsage(argv[0]);
        return 2;
    }

    if (log_path.empty()) {
        log_path = manager_config.data_root + "/daemon.log";
    }

    nsmount::NamespaceManager manager(manager_config);
    std::string error;
    if (!manager.EnsureLayout(error)) {
        std::fprintf(stderr, "nsmount-daemon: cannot initialize layout: %s\n", error.c_str());
        return 1;
    }

    // The lock must be acquired before the log is truncated: a duplicate
    // daemon launched during a soft reboot must not erase the live log.
    int lock_fd = -1;
    const std::string lock_path = manager_config.data_root + "/daemon.lock";
    if (!AcquireSingleInstanceLock(lock_path, lock_fd, error)) {
        std::fprintf(stderr, "nsmount-daemon: %s\n", error.c_str());
        return 1;
    }
    if (!RedirectOutputToLog(log_path, error)) {
        std::fprintf(stderr, "nsmount-daemon: %s\n", error.c_str());
        close(lock_fd);
        return 1;
    }

    std::fprintf(stderr, "nsmount-daemon %s starting (pid=%d, data_root=%s)\n",
                 kVersion, static_cast<int>(getpid()),
                 manager_config.data_root.c_str());

    nsmount::DaemonServer server(server_config, manager);
    if (!server.Start(error)) {
        std::fprintf(stderr, "nsmount-daemon: cannot start: %s\n", error.c_str());
        close(lock_fd);
        return 1;
    }
    server.Run();
    server.Stop();
    manager.Shutdown();
    std::fprintf(stderr, "nsmount-daemon: stopped\n");
    close(lock_fd);
    return 0;
}
