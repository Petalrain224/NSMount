// SPDX-License-Identifier: Apache-2.0
#include "nsmount_config.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>

namespace nsmount {
namespace {

std::string Trim(const std::string& value) {
    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
    size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return value.substr(begin, end - begin);
}

std::vector<std::string> SplitWhitespace(const std::string& line) {
    std::vector<std::string> result;
    std::istringstream stream(line);
    std::string token;
    while (stream >> token) result.push_back(token);
    return result;
}

std::string StripComment(const std::string& line) {
    // Paths with whitespace are intentionally unsupported. '#' begins a
    // comment at the start of the line or after whitespace.
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '#' && (i == 0 || std::isspace(static_cast<unsigned char>(line[i - 1])))) {
            return line.substr(0, i);
        }
    }
    return line;
}

bool ParseDecimal32(const std::string& value, int32_t& out) {
    if (value.empty()) return false;
    uint64_t number = 0;
    for (char ch : value) {
        if (ch < '0' || ch > '9') return false;
        number = number * 10 + static_cast<unsigned>(ch - '0');
        if (number > 0x7fffffffULL) return false;
    }
    out = static_cast<int32_t>(number);
    return true;
}

bool ParseOctalMode(const std::string& value, uint32_t& out) {
    if (value.empty() || value.size() > 6) return false;
    uint32_t mode = 0;
    for (char ch : value) {
        if (ch < '0' || ch > '7') return false;
        mode = mode * 8 + static_cast<unsigned>(ch - '0');
    }
    if (mode > 07777U) return false;
    out = mode;
    return true;
}

std::string NormalizeAbsolutePath(const std::string& value) {
    if (value.empty() || value.front() != '/') return value;
    std::string out;
    out.reserve(value.size());
    bool previous_slash = false;
    for (char ch : value) {
        if (ch == '/') {
            if (!previous_slash) out.push_back(ch);
            previous_slash = true;
        } else {
            out.push_back(ch);
            previous_slash = false;
        }
    }
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

bool IsValidTmpfsSize(const std::string& value) {
    if (value.empty() || value.size() > 24) return false;
    size_t digits = value.size();
    const char last = value.back();
    if (last == 'k' || last == 'K' || last == 'm' || last == 'M' ||
        last == 'g' || last == 'G' || last == 't' || last == 'T') {
        --digits;
    }
    if (digits == 0) return false;
    for (size_t i = 0; i < digits; ++i) {
        if (value[i] < '0' || value[i] > '9') return false;
    }
    return true;
}

bool IsValidSelinuxContext(const std::string& value) {
    if (value.empty() || value.size() > 512) return false;
    // Accept both regular object contexts (u:object_r:...) and process/other
    // contexts that are valid arguments to chcon / context=.
    if (value.find(':') == std::string::npos) return false;
    for (char ch : value) {
        if (ch <= 32 || ch >= 127 || ch == '\'' || ch == '"') return false;
    }
    return true;
}

bool ApplyOption(const std::string& option, MountSpec& spec, std::string& error) {
    if (option.empty()) return true;
    if (option == "ro") {
        spec.read_only = true;
        return true;
    }
    if (option == "recursive") {
        if (spec.type != MountType::kBind) {
            error = "recursive is only valid for bind mounts";
            return false;
        }
        spec.recursive = true;
        return true;
    }
    if (option == "nosuid") {
        spec.no_suid = true;
        return true;
    }
    if (option == "nodev") {
        spec.no_dev = true;
        return true;
    }
    if (option == "noexec") {
        spec.no_exec = true;
        return true;
    }
    if (option == "access=app") {
        spec.copy_app_access = true;
        return true;
    }
    if (option.rfind("uid=", 0) == 0) {
        if (!ParseDecimal32(option.substr(4), spec.uid)) {
            error = "invalid uid option";
            return false;
        }
        spec.has_uid = true;
        return true;
    }
    if (option.rfind("gid=", 0) == 0) {
        if (!ParseDecimal32(option.substr(4), spec.gid)) {
            error = "invalid gid option";
            return false;
        }
        spec.has_gid = true;
        return true;
    }
    if (option.rfind("mode=", 0) == 0) {
        if (!ParseOctalMode(option.substr(5), spec.mode)) {
            error = "invalid mode option (expected octal 0..07777)";
            return false;
        }
        spec.has_mode = true;
        return true;
    }
    if (option.rfind("context=", 0) == 0) {
        const std::string context = option.substr(8);
        if (context != "auto" && context != "app" && !IsValidSelinuxContext(context)) {
            error = "invalid SELinux context option";
            return false;
        }
        spec.selinux_context = context;
        return true;
    }
    error = "unknown mount option: " + option;
    return false;
}

bool ParseOptions(const std::vector<std::string>& raw, size_t first, size_t end,
                  MountSpec& spec, std::string& error) {
    for (size_t i = first; i < end && i < raw.size(); ++i) {
        size_t begin = 0;
        while (begin <= raw[i].size()) {
            const size_t comma = raw[i].find(',', begin);
            const std::string option = raw[i].substr(
                begin, comma == std::string::npos ? std::string::npos : comma - begin);
            if (!ApplyOption(option, spec, error)) return false;
            if (comma == std::string::npos) break;
            begin = comma + 1;
        }
    }
    return true;
}

bool ReadAll(int fd, size_t max_bytes, std::string& out, std::string& error) {
    out.clear();
    char buffer[4096];
    while (true) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            error = std::string("read failed: ") + strerror(errno);
            return false;
        }
        if (count == 0) break;
        if (out.size() + static_cast<size_t>(count) > max_bytes) {
            error = "configuration file exceeds size limit";
            return false;
        }
        out.append(buffer, static_cast<size_t>(count));
    }
    return true;
}

}  // namespace

bool IsValidSpaceId(const std::string& value) {
    if (value.empty() || value.size() > 64) return false;
    const auto valid_first = [](char ch) {
        return std::isalnum(static_cast<unsigned char>(ch)) != 0;
    };
    if (!valid_first(value.front())) return false;
    for (char ch : value) {
        if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '_' || ch == '-')) {
            return false;
        }
    }
    return true;
}

bool IsValidPackageName(const std::string& value) {
    if (value.empty() || value.size() > 255) return false;
    bool has_dot = false;
    size_t segment_start = 0;
    for (size_t i = 0; i <= value.size(); ++i) {
        if (i == value.size() || value[i] == '.') {
            if (i == segment_start) return false;
            const char first = value[segment_start];
            if (!(std::isalpha(static_cast<unsigned char>(first)) || first == '_')) return false;
            for (size_t j = segment_start + 1; j < i; ++j) {
                const char ch = value[j];
                if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '_')) return false;
            }
            if (i < value.size()) has_dot = true;
            segment_start = i + 1;
        }
    }
    return has_dot;
}

bool IsSafeAbsolutePath(const std::string& value) {
    if (value.empty() || value.size() > 4096 || value.front() != '/') return false;
    if (value == "/") return false;
    if (value.find('\0') != std::string::npos || value.find('\n') != std::string::npos ||
        value.find('\r') != std::string::npos) return false;
    size_t start = 0;
    while (start < value.size()) {
        const size_t slash = value.find('/', start);
        const std::string part = value.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part == "..") return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

bool ParseAppsConf(const std::string& text, std::vector<AppMapping>& out,
                   std::string& error) {
    out.clear();
    if (text.size() > kMaxConfigBytes) {
        error = "apps.conf is too large";
        return false;
    }
    std::set<std::string> packages;
    std::istringstream stream(text);
    std::string raw_line;
    size_t line_number = 0;
    while (std::getline(stream, raw_line)) {
        ++line_number;
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();
        const std::string line = Trim(StripComment(raw_line));
        if (line.empty()) continue;
        const auto fields = SplitWhitespace(line);
        if (fields.size() != 2) {
            error = "apps.conf line " + std::to_string(line_number) +
                    ": expected '<package> <space-id>'";
            return false;
        }
        if (!IsValidPackageName(fields[0])) {
            error = "apps.conf line " + std::to_string(line_number) +
                    ": invalid package name";
            return false;
        }
        if (!IsValidSpaceId(fields[1])) {
            error = "apps.conf line " + std::to_string(line_number) +
                    ": invalid space id";
            return false;
        }
        if (!packages.insert(fields[0]).second) {
            error = "apps.conf line " + std::to_string(line_number) +
                    ": duplicate package mapping";
            return false;
        }
        out.push_back(AppMapping{fields[0], fields[1]});
    }
    return true;
}

bool ParseMountsConf(const std::string& text, std::vector<MountSpec>& out,
                     std::string& error) {
    out.clear();
    if (text.size() > kMaxConfigBytes) {
        error = "mounts.conf is too large";
        return false;
    }
    std::istringstream stream(text);
    std::string raw_line;
    size_t line_number = 0;
    while (std::getline(stream, raw_line)) {
        ++line_number;
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();
        const std::string line = Trim(StripComment(raw_line));
        if (line.empty()) continue;
        const auto fields = SplitWhitespace(line);
        if (fields.empty()) continue;
        const std::string line_error = "mounts.conf line " + std::to_string(line_number) + ": ";

        MountSpec spec;
        const std::string& command = fields[0];

        if (command == "bind") {
            if (fields.size() < 3) {
                error = line_error + "bind requires <source> <target>";
                return false;
            }
            spec.type = MountType::kBind;
            spec.source = NormalizeAbsolutePath(fields[1]);
            spec.target = NormalizeAbsolutePath(fields[2]);
            if (!IsSafeAbsolutePath(spec.source)) {
                error = line_error + "bind source must be a safe absolute path";
                return false;
            }
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "bind target must be a safe absolute path";
                return false;
            }
            if (!ParseOptions(fields, 3, fields.size(), spec, error)) {
                error = line_error + error;
                return false;
            }
        } else if (command == "tmpfs") {
            if (fields.size() < 2) {
                error = line_error + "tmpfs requires <target>";
                return false;
            }
            spec.type = MountType::kTmpfs;
            spec.target = NormalizeAbsolutePath(fields[1]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "tmpfs target must be a safe absolute path";
                return false;
            }
            spec.tmpfs_size = "16m";
            for (size_t i = 2; i < fields.size(); ++i) {
                const std::string& token = fields[i];
                if (token.rfind("size=", 0) == 0) {
                    const std::string size = token.substr(5);
                    if (!IsValidTmpfsSize(size)) {
                        error = line_error + "invalid tmpfs size";
                        return false;
                    }
                    spec.tmpfs_size = size;
                    continue;
                }
                if (token.find('=') == std::string::npos &&
                    token.find(',') == std::string::npos &&
                    IsValidTmpfsSize(token)) {
                    // Backwards-compatible positional size: tmpfs <dst> 64m
                    spec.tmpfs_size = token;
                    continue;
                }
                if (!ParseOptions(fields, i, i + 1, spec, error)) {
                    error = line_error + error;
                    return false;
                }
            }
        } else if (command == "mount") {
            if (fields.size() < 4) {
                error = line_error + "mount requires <source|none> <target> -t <fstype>";
                return false;
            }
            spec.type = MountType::kMount;
            spec.source = NormalizeAbsolutePath(fields[1]);
            if (fields[1] != "none" && !IsSafeAbsolutePath(spec.source)) {
                error = line_error + "mount source must be 'none' or a safe absolute path";
                return false;
            }
            if (fields[1] == "none") spec.source = "none";
            spec.target = NormalizeAbsolutePath(fields[2]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "mount target must be a safe absolute path";
                return false;
            }
            bool has_type = false;
            for (size_t i = 3; i < fields.size(); ++i) {
                if (fields[i] == "-t") {
                    if (i + 1 >= fields.size() || fields[++i].empty() ||
                        fields[i].size() > 64) {
                        error = line_error + "mount requires a valid -t filesystem type";
                        return false;
                    }
                    spec.fstype = fields[i];
                    has_type = true;
                } else if (fields[i] == "-o") {
                    if (i + 1 >= fields.size()) {
                        error = line_error + "mount -o requires an option string";
                        return false;
                    }
                    if (!spec.mount_options.empty()) spec.mount_options += ",";
                    spec.mount_options += fields[++i];
                } else if (!ParseOptions(fields, i, i + 1, spec, error)) {
                    error = line_error + error;
                    return false;
                }
            }
            if (!has_type || spec.fstype.empty()) {
                error = line_error + "mount requires -t <fstype>";
                return false;
            }
        } else if (command == "umount") {
            if (fields.size() < 2) {
                error = line_error + "umount requires <target>";
                return false;
            }
            spec.type = MountType::kUmount;
            spec.target = NormalizeAbsolutePath(fields[1]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "umount target must be a safe absolute path";
                return false;
            }
            for (size_t i = 2; i < fields.size(); ++i) {
                if (fields[i] == "lazy") spec.lazy = true;
                else if (fields[i] == "recursive") spec.recursive = true;
                else if (fields[i] == "optional") spec.optional = true;
                else {
                    error = line_error + "unknown umount option: " + fields[i];
                    return false;
                }
            }
        } else if (command == "remount") {
            if (fields.size() < 2) {
                error = line_error + "remount requires <target>";
                return false;
            }
            spec.type = MountType::kRemount;
            spec.target = NormalizeAbsolutePath(fields[1]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "remount target must be a safe absolute path";
                return false;
            }
            for (size_t i = 2; i < fields.size(); ++i) {
                if (fields[i] == "ro") spec.read_only = true;
                else if (fields[i] == "rw") spec.read_write = true;
                else if (fields[i] == "-o") {
                    if (i + 1 >= fields.size()) {
                        error = line_error + "remount -o requires an option string";
                        return false;
                    }
                    if (!spec.mount_options.empty()) spec.mount_options += ",";
                    spec.mount_options += fields[++i];
                } else {
                    error = line_error + "unknown remount option: " + fields[i];
                    return false;
                }
            }
        } else if (command == "move") {
            if (fields.size() != 3) {
                error = line_error + "move requires <source> <target>";
                return false;
            }
            spec.type = MountType::kMove;
            spec.source = NormalizeAbsolutePath(fields[1]);
            spec.target = NormalizeAbsolutePath(fields[2]);
            if (!IsSafeAbsolutePath(spec.source) || !IsSafeAbsolutePath(spec.target)) {
                error = line_error + "move source and target must be safe absolute paths";
                return false;
            }
        } else if (command == "propagate") {
            if (fields.size() != 3) {
                error = line_error + "propagate requires <target> <mode>";
                return false;
            }
            spec.type = MountType::kPropagate;
            spec.target = NormalizeAbsolutePath(fields[1]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "propagate target must be a safe absolute path";
                return false;
            }
            if (fields[2] == "private") spec.propagate = PropagateMode::kPrivate;
            else if (fields[2] == "shared") spec.propagate = PropagateMode::kShared;
            else if (fields[2] == "slave") spec.propagate = PropagateMode::kSlave;
            else if (fields[2] == "unbindable") spec.propagate = PropagateMode::kUnbindable;
            else {
                error = line_error + "invalid propagate mode: " + fields[2];
                return false;
            }
        } else if (command == "mkdir") {
            if (fields.size() < 2) {
                error = line_error + "mkdir requires <path>";
                return false;
            }
            spec.type = MountType::kMkdir;
            spec.target = NormalizeAbsolutePath(fields[1]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "mkdir target must be a safe absolute path";
                return false;
            }
            for (size_t i = 2; i < fields.size(); ++i) {
                if (fields[i] == "parents") {
                    spec.parents = true;
                } else if (fields[i].rfind("uid=", 0) == 0) {
                    if (!ParseDecimal32(fields[i].substr(4), spec.uid)) {
                        error = line_error + "invalid uid option";
                        return false;
                    }
                    spec.has_uid = true;
                } else if (fields[i].rfind("gid=", 0) == 0) {
                    if (!ParseDecimal32(fields[i].substr(4), spec.gid)) {
                        error = line_error + "invalid gid option";
                        return false;
                    }
                    spec.has_gid = true;
                } else if (fields[i].rfind("mode=", 0) == 0) {
                    if (!ParseOctalMode(fields[i].substr(5), spec.mode)) {
                        error = line_error + "invalid mode option (expected octal 0..07777)";
                        return false;
                    }
                    spec.has_mode = true;
                } else if (fields[i].rfind("context=", 0) == 0) {
                    const std::string context = fields[i].substr(8);
                    if (context != "auto" && context != "app" &&
                        !IsValidSelinuxContext(context)) {
                        error = line_error + "invalid SELinux context option";
                        return false;
                    }
                    spec.selinux_context = context;
                } else {
                    error = line_error + "unknown mkdir option: " + fields[i];
                    return false;
                }
            }
        } else if (command == "chown") {
            if (fields.size() < 3) {
                error = line_error + "chown requires <uid>[:<gid>] <path>";
                return false;
            }
            spec.type = MountType::kChown;
            const size_t colon = fields[1].find(':');
            const std::string uid_text = fields[1].substr(0, colon);
            const std::string gid_text =
                colon == std::string::npos ? std::string() : fields[1].substr(colon + 1);
            if (!ParseDecimal32(uid_text, spec.uid)) {
                error = line_error + "invalid chown uid";
                return false;
            }
            spec.has_uid = true;
            if (colon != std::string::npos) {
                if (!ParseDecimal32(gid_text, spec.gid)) {
                    error = line_error + "invalid chown gid";
                    return false;
                }
                spec.has_gid = true;
            }
            spec.target = NormalizeAbsolutePath(fields[2]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "chown path must be a safe absolute path";
                return false;
            }
            for (size_t i = 3; i < fields.size(); ++i) {
                if (fields[i] == "recursive") spec.recursive = true;
                else {
                    error = line_error + "unknown chown option: " + fields[i];
                    return false;
                }
            }
        } else if (command == "chmod") {
            if (fields.size() < 3) {
                error = line_error + "chmod requires <mode> <path>";
                return false;
            }
            spec.type = MountType::kChmod;
            if (!ParseOctalMode(fields[1], spec.mode)) {
                error = line_error + "invalid chmod mode (expected octal 0..07777)";
                return false;
            }
            spec.has_mode = true;
            spec.target = NormalizeAbsolutePath(fields[2]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "chmod path must be a safe absolute path";
                return false;
            }
            for (size_t i = 3; i < fields.size(); ++i) {
                if (fields[i] == "recursive") spec.recursive = true;
                else {
                    error = line_error + "unknown chmod option: " + fields[i];
                    return false;
                }
            }
        } else if (command == "chcon") {
            if (fields.size() < 3) {
                error = line_error + "chcon requires <context> <path>";
                return false;
            }
            spec.type = MountType::kChcon;
            if (!IsValidSelinuxContext(fields[1])) {
                error = line_error + "invalid SELinux context";
                return false;
            }
            spec.selinux_context = fields[1];
            spec.target = NormalizeAbsolutePath(fields[2]);
            if (!IsSafeAbsolutePath(spec.target)) {
                error = line_error + "chcon path must be a safe absolute path";
                return false;
            }
            for (size_t i = 3; i < fields.size(); ++i) {
                if (fields[i] == "recursive") spec.recursive = true;
                else {
                    error = line_error + "unknown chcon option: " + fields[i];
                    return false;
                }
            }
        } else if (command == "exec") {
            spec.type = MountType::kExec;
            size_t pos = line.find("exec") + 4;
            while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) {
                ++pos;
            }
            if (pos + 3 <= line.size() && line.compare(pos, 3, "as=") == 0) {
                size_t end = pos;
                while (end < line.size() &&
                       !std::isspace(static_cast<unsigned char>(line[end]))) {
                    ++end;
                }
                const std::string value = line.substr(pos + 3, end - pos - 3);
                if (value == "root" || value == "0") {
                    spec.exec_uid = 0;
                } else if (!ParseDecimal32(value, spec.exec_uid) || spec.exec_uid < 0) {
                    error = line_error + "invalid exec as= user";
                    return false;
                }
                pos = end;
                while (pos < line.size() &&
                       std::isspace(static_cast<unsigned char>(line[pos]))) {
                    ++pos;
                }
            }
            spec.command = Trim(line.substr(pos));
            if (spec.command.empty()) {
                error = line_error + "exec requires a command";
                return false;
            }
        } else {
            error = line_error + "unknown command '" + command + "'";
            return false;
        }
        out.push_back(std::move(spec));
    }
    return true;
}

bool ReadConfigFile(const std::string& path, std::string& out, std::string& error,
                    bool require_root_owned) {
    out.clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) {
            error = "file does not exist: " + path;
        } else {
            error = "cannot open " + path + ": " + strerror(errno);
        }
        return false;
    }
    struct stat st {};
    const bool stat_ok = fstat(fd, &st) == 0;
    if (!stat_ok || !S_ISREG(st.st_mode)) {
        error = "not a regular file: " + path;
        close(fd);
        return false;
    }
    if (require_root_owned && (st.st_uid != 0 || (st.st_mode & 0022) != 0)) {
        error = "configuration must be root-owned and not group/world writable: " + path;
        close(fd);
        return false;
    }
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxConfigBytes) {
        error = "configuration file is too large: " + path;
        close(fd);
        return false;
    }
    const bool ok = ReadAll(fd, kMaxConfigBytes, out, error);
    close(fd);
    return ok;
}

bool LookupAppSpace(const std::vector<AppMapping>& mappings,
                    const std::string& package_name, std::string& out_space) {
    for (const auto& mapping : mappings) {
        if (mapping.package_name == package_name) {
            out_space = mapping.space_id;
            return true;
        }
    }
    out_space.clear();
    return false;
}

}  // namespace nsmount
