// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>
#include <string.h>

#include <string>

#include "daemon_server.h"
#include "namespace_manager.h"
#include "nsmount_config.h"

namespace {

constexpr const char* kVersion = "0.1.0";

void PrintUsage(const char* program) {
    std::printf(
        "Usage: %s [--data-root PATH] [--socket NAME] [--version] [--help]\n"
        "\n"
        "  --data-root PATH  configuration root (default: %s)\n"
        "  --socket NAME     abstract Unix socket name (default: %s)\n"
        "  --version         print version and exit\n"
        "  --help            print this help and exit\n",
        program, nsmount::kDefaultDataRoot, nsmount::kDefaultSocketName);
}

}  // namespace

int main(int argc, char** argv) {
    nsmount::NamespaceManagerConfig manager_config;
    nsmount::DaemonServerConfig server_config;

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
        if (arg == "--data-root" || arg == "--socket") {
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

    nsmount::NamespaceManager manager(manager_config);
    std::string error;
    if (!manager.EnsureLayout(error)) {
        std::fprintf(stderr, "nsmount-daemon: cannot initialize layout: %s\n", error.c_str());
        return 1;
    }

    nsmount::DaemonServer server(server_config, manager);
    if (!server.Start(error)) {
        std::fprintf(stderr, "nsmount-daemon: cannot start: %s\n", error.c_str());
        return 1;
    }
    server.Run();
    server.Stop();
    manager.Shutdown();
    std::fprintf(stderr, "nsmount-daemon: stopped\n");
    return 0;
}
