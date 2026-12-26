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
               "tmpfs /mnt/nsmount/cache 64m nosuid,nodev,noexec mode=0770\n"
               "tmpfs /mnt/nsmount/default size=32m\n"
               "mount /dev/block/example /mnt/nsmount/ext -t ext4 -o ro,nosuid\n"
               "umount /mnt/nsmount/cache lazy recursive optional\n"
               "remount /mnt/nsmount/src ro -o noatime\n"
               "move /mnt/nsmount/a /mnt/nsmount/b\n"
               "propagate /mnt/nsmount shared\n"
               "mkdir /mnt/nsmount/dir uid=1000 gid=1000 mode=0770 parents\n"
               "chown 1000:1000 /mnt/nsmount/dir recursive\n"
               "chmod 0755 /mnt/nsmount/dir recursive\n"
               "chcon u:object_r:app_data_file:s0 /mnt/nsmount/dir\n"
               "exec as=0 echo hello world\n",
               specs, error),
           "valid mounts.conf should parse");
    Expect(specs.size() == 13, "expected thirteen command specs");
    if (specs.size() == 13) {
        Expect(specs[0].type == nsmount::MountType::kBind && specs[0].read_only &&
                   specs[0].recursive && specs[0].copy_app_access,
               "bind options should be parsed");
        Expect(specs[1].type == nsmount::MountType::kTmpfs && specs[1].no_suid &&
                   specs[1].no_dev && specs[1].no_exec && specs[1].has_mode &&
                   specs[1].tmpfs_size == "64m",
               "tmpfs options should be parsed");
        Expect(specs[2].type == nsmount::MountType::kTmpfs &&
                   specs[2].tmpfs_size == "32m",
               "tmpfs default and size= syntax should parse");
        Expect(specs[3].type == nsmount::MountType::kMount &&
                   specs[3].fstype == "ext4" &&
                   specs[3].mount_options == "ro,nosuid",
               "mount -t/-o should parse");
        Expect(specs[4].type == nsmount::MountType::kUmount && specs[4].lazy &&
                   specs[4].recursive && specs[4].optional,
               "umount flags should parse");
        Expect(specs[5].type == nsmount::MountType::kRemount && specs[5].read_only &&
                   specs[5].mount_options == "noatime",
               "remount options should parse");
        Expect(specs[6].type == nsmount::MountType::kMove &&
                   specs[6].source == "/mnt/nsmount/a" &&
                   specs[6].target == "/mnt/nsmount/b",
               "move paths should parse");
        Expect(specs[7].type == nsmount::MountType::kPropagate &&
                   specs[7].propagate == nsmount::PropagateMode::kShared,
               "propagate mode should parse");
        Expect(specs[8].type == nsmount::MountType::kMkdir && specs[8].parents &&
                   specs[8].uid == 1000 && specs[8].gid == 1000 && specs[8].has_mode,
               "mkdir options should parse");
        Expect(specs[9].type == nsmount::MountType::kChown && specs[9].uid == 1000 &&
                   specs[9].gid == 1000 && specs[9].recursive,
               "chown should parse");
        Expect(specs[10].type == nsmount::MountType::kChmod && specs[10].mode == 0755 &&
                   specs[10].recursive,
               "chmod should parse");
        Expect(specs[11].type == nsmount::MountType::kChcon &&
                   specs[11].selinux_context == "u:object_r:app_data_file:s0",
               "chcon should parse");
        Expect(specs[12].type == nsmount::MountType::kExec &&
                   specs[12].exec_uid == 0 &&
                   specs[12].command == "echo hello world",
               "exec command should parse");
    }

    Expect(!nsmount::ParseMountsConf("bind relative /mnt/x\n", specs, error),
           "relative bind source must be rejected");
    Expect(!nsmount::ParseMountsConf("tmpfs /mnt/x not-a-size\n", specs, error),
           "invalid tmpfs size must be rejected");
    Expect(!nsmount::ParseMountsConf("mount /a /mnt/x -o ro\n", specs, error),
           "mount without -t must be rejected");
    Expect(!nsmount::ParseMountsConf("propagate /mnt/x bogus\n", specs, error),
           "invalid propagate mode must be rejected");
    Expect(nsmount::ParseMountsConf(
               "bind /a /mnt/x\nremount /mnt/x ro\nbind /b /mnt/x\n",
               specs, error) &&
               specs.size() == 3,
           "repeated targets should be allowed for command sequences");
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

void TestIpcResponseFdList() {
    int sockets[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
        Expect(false, "response socketpair should succeed");
        return;
    }
    int first_pipe[2] = {-1, -1};
    int second_pipe[2] = {-1, -1};
    if (pipe2(first_pipe, O_CLOEXEC) != 0 || pipe2(second_pipe, O_CLOEXEC) != 0) {
        Expect(false, "response pipes should be created");
        close(sockets[0]);
        close(sockets[1]);
        return;
    }
    std::string error;
    const std::vector<int> fds = {first_pipe[0], second_pipe[0]};
    Expect(nsmount::SendResponseWithFds(
               sockets[0], nsmount::EncodeResponse(nsmount::IpcStatus::kOk, "space"),
               fds, error),
           "response with two FDs should send");
    nsmount::IpcStatus status = nsmount::IpcStatus::kError;
    std::string space;
    std::vector<int> received;
    Expect(nsmount::ReceiveResponseWithFds(sockets[1], status, space, received, error),
           "response with two FDs should receive");
    Expect(status == nsmount::IpcStatus::kOk && space == "space" &&
               received.size() == 2,
           "response with two FDs should retain payload and FDs");
    if (received.size() == 2) {
        struct stat first_st {};
        struct stat second_st {};
        struct stat received_first {};
        struct stat received_second {};
        Expect(fstat(first_pipe[0], &first_st) == 0 &&
                   fstat(second_pipe[0], &second_st) == 0 &&
                   fstat(received[0], &received_first) == 0 &&
                   fstat(received[1], &received_second) == 0 &&
                   first_st.st_ino == received_first.st_ino &&
                   second_st.st_ino == received_second.st_ino,
               "received response FDs should identify the original pipes");
    }
    for (int fd : received) close(fd);
    close(first_pipe[0]);
    close(first_pipe[1]);
    close(second_pipe[0]);
    close(second_pipe[1]);
    close(sockets[0]);
    close(sockets[1]);
}

}  // namespace

int main() {
    TestAppsConf();
    TestMountsConf();
    TestIpc();
    TestIpcFdTransport();
    TestIpcResponseFdList();
    if (failures != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    std::printf("all nsmount configuration/IPC tests passed\n");
    return 0;
}
