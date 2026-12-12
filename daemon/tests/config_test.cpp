// SPDX-License-Identifier: Apache-2.0
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <string>
#include <vector>

#include "nsmount_config.h"
#include "nsmount_ipc.h"

namespace {

int failures = 0;

void Expect(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

void TestAppsConf() {
    std::string error;
    std::vector<nsmount::AppMapping> mappings;
    Expect(nsmount::ParseAppsConf(
               "# comment\ncom.example.one work\ncom.example.two media # trailing\n",
               mappings, error),
           "valid apps.conf should parse");
    Expect(mappings.size() == 2, "expected two app mappings");
    std::string space;
    Expect(nsmount::LookupAppSpace(mappings, "com.example.two", space) && space == "media",
           "lookup should return mapped space");
    Expect(!nsmount::LookupAppSpace(mappings, "com.example.none", space),
           "unmapped package should not resolve");

    mappings.clear();
    Expect(!nsmount::ParseAppsConf("com.example.one work\ncom.example.one media\n",
                                   mappings, error),
           "duplicate package mapping must be rejected");
    Expect(!nsmount::ParseAppsConf("com.example.one ../escape\n", mappings, error),
           "invalid space id must be rejected");
    Expect(!nsmount::ParseAppsConf("com.example.one work extra\n", mappings, error),
           "extra field must be rejected");
}

void TestMountsConf() {
    std::string error;
    std::vector<nsmount::MountSpec> specs;
    Expect(nsmount::ParseMountsConf(
               "bind /data/local/tmp/src /mnt/nsmount/src ro,recursive,access=app\n"
               "tmpfs /mnt/nsmount/cache 64m nosuid,nodev,noexec mode=0770\n",
               specs, error),
           "valid mounts.conf should parse");
    Expect(specs.size() == 2, "expected two mount specs");
    Expect(specs[0].type == nsmount::MountType::kBind && specs[0].read_only &&
               specs[0].recursive && specs[0].copy_app_access,
           "bind options should be parsed");
    Expect(specs[1].type == nsmount::MountType::kTmpfs && specs[1].no_suid &&
               specs[1].no_dev && specs[1].no_exec && specs[1].has_mode,
           "tmpfs options should be parsed");

   Expect(!nsmount::ParseMountsConf("bind relative /mnt/x\n", specs, error),
           "relative bind source must be rejected");
    Expect(!nsmount::ParseMountsConf("tmpfs /mnt/x not-a-size\n", specs, error),
           "invalid tmpfs size must be rejected");
    Expect(!nsmount::ParseMountsConf(
               "bind /a /mnt/x\nbind /b /mnt/x\n", specs, error),
           "duplicate targets must be rejected");
}

void TestIpc() {
    nsmount::Request request;
    request.type = nsmount::RequestType::kGetNamespace;
    request.uid = 10123;
    request.pid = 4242;
    request.gid = 10123;
    request.package_name = "com.example.app";
    request.app_data_dir = "/data/user/0/com.example.app";
    const std::string encoded = nsmount::EncodeRequest(request);
    nsmount::Request decoded;
    std::string error;
    Expect(!encoded.empty() && nsmount::DecodeRequest(encoded, decoded, error),
           "request should round-trip");
    Expect(decoded.type == request.type && decoded.package_name == request.package_name &&
               decoded.uid == request.uid && decoded.pid == request.pid &&
               decoded.gid == request.gid && decoded.app_data_dir == request.app_data_dir,
           "decoded request should match");

    nsmount::IpcStatus status = nsmount::IpcStatus::kError;
    std::string space;
    const std::string response = nsmount::EncodeResponse(nsmount::IpcStatus::kOk, "work");
    Expect(nsmount::DecodeResponse(response, status, space, error) &&
               status == nsmount::IpcStatus::kOk && space == "work",
           "response should round-trip");
}

void TestIpcFdTransport() {
    int sockets[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
        Expect(false, "socketpair should succeed");
        return;
    }

    nsmount::Request request;
    request.type = nsmount::RequestType::kGetNamespace;
    request.uid = 10123;
    request.pid = 4242;
    request.gid = 10123;
    request.package_name = "com.example.app";
    request.app_data_dir = "/data/user/0/com.example.app";

    int source_pipe[2] = {-1, -1};
    if (pipe2(source_pipe, O_CLOEXEC) != 0) {
        Expect(false, "pipe2 should succeed");
        close(sockets[0]);
        close(sockets[1]);
        return;
    }

    std::string error;
    Expect(nsmount::SendRequestWithFd(sockets[0], request, source_pipe[0], error),
           "request with FD should send");
    nsmount::Request received;
    int received_fd = -1;
    Expect(nsmount::ReceiveRequestWithFd(sockets[1], received, received_fd, error),
           "request with FD should receive");
    Expect(received_fd >= 0, "request receiver should obtain the attached FD");
    Expect(received.package_name == request.package_name &&
               received.type == request.type && received.uid == request.uid,
           "received request with FD should keep its payload");

    struct stat source_st {};
    struct stat received_st {};
    Expect(received_fd >= 0 && fstat(source_pipe[0], &source_st) == 0 &&
               fstat(received_fd, &received_st) == 0 &&
               source_st.st_dev == received_st.st_dev &&
               source_st.st_ino == received_st.st_ino,
           "received FD should identify the original pipe");

    error.clear();
    Expect(nsmount::SendRequest(sockets[0], request, error),
           "request without FD should send");
    nsmount::Request received_plain;
    int plain_fd = -1;
    Expect(nsmount::ReceiveRequestWithFd(sockets[1], received_plain, plain_fd, error),
           "request without FD should receive");
    Expect(plain_fd == -1, "plain request must not manufacture an FD");

    if (received_fd >= 0) close(received_fd);
    close(source_pipe[0]);
    close(source_pipe[1]);
    close(sockets[0]);
    close(sockets[1]);
}

}  // namespace

int main() {
    TestAppsConf();
    TestMountsConf();
    TestIpc();
    TestIpcFdTransport();
    if (failures != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    std::printf("all nsmount configuration/IPC tests passed\n");
    return 0;
}
