// SPDX-License-Identifier: Apache-2.0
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

}  // namespace

int main() {
    TestAppsConf();
    TestMountsConf();
    TestIpc();
    if (failures != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    std::printf("all nsmount configuration/IPC tests passed\n");
    return 0;
}
