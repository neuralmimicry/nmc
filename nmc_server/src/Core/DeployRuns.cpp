// DeployRuns.cpp
// See DeployRuns.h. The runner side lives in SwarmHPC
// (roles/continuum_nmc_deploy_runner); docs/DEPLOY.md describes the contract.

#include "DeployRuns.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <functional>
#include <fcntl.h>
#include <map>
#include <regex>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace NMC::Server::DeployRuns {

namespace {

constexpr size_t kMaxStatusBytes = 64 * 1024;
constexpr size_t kMaxAllowlistPlaybooks = 64;

// Read a regular file of at most maxBytes without following a symlink. When
// tail is set, a larger file is read from its last maxBytes.
bool readFile(const std::string& path, size_t maxBytes, bool tail, std::string& out, bool& truncated) {
    truncated = false;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        ::close(fd);
        return false;
    }
    size_t size = static_cast<size_t>(info.st_size);
    off_t start = 0;
    if (size > maxBytes) {
        if (!tail) {
            ::close(fd);
            return false;
        }
        start = static_cast<off_t>(size - maxBytes);
        size = maxBytes;
        truncated = true;
    }
    out.assign(size, '\0');
    size_t offset = 0;
    while (offset < size) {
        const ssize_t count = ::pread(fd, out.data() + offset, size - offset, start + static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += static_cast<size_t>(count);
    }
    out.resize(offset);
    ::close(fd);
    return true;
}

bool isDirectory(const std::string& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

std::vector<std::string> entries(const std::string& dir) {
    std::vector<std::string> names;
    DIR* handle = ::opendir(dir.c_str());
    if (!handle) return names;
    while (const dirent* entry = ::readdir(handle)) {
        names.emplace_back(entry->d_name);
    }
    ::closedir(handle);
    return names;
}

Json readJsonObject(const std::string& path) {
    std::string content;
    bool truncated = false;
    if (!readFile(path, kMaxStatusBytes, false, content, truncated)) return Json();
    Json parsed = Json::parse(sanitizeUtf8(content), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return Json();
    return parsed;
}

// Only these status fields leave the server; the runner may write more.
Json publicStatus(const Json& status) {
    static const char* const kFields[] = {"id", "playbook", "file", "check", "state", "exit_code", "commit",
                                          "requested_by", "requested_at_ms", "started_at_ms", "finished_at_ms",
                                          "detail"};
    Json out = Json::object();
    for (const char* field : kFields) {
        if (status.contains(field)) out[field] = status[field];
    }
    return out;
}

Response error(int status, const std::string& message) {
    return {status, {{"success", false}, {"message", message}}};
}

} // namespace

bool validPlaybookName(const std::string& name) {
    static const std::regex pattern("^[a-z0-9][a-z0-9-]{0,62}$");
    return std::regex_match(name, pattern);
}

bool validPlaybookFile(const std::string& file) {
    static const std::regex pattern(R"(^[A-Za-z0-9][A-Za-z0-9_.-]{0,126}\.ya?ml$)");
    return std::regex_match(file, pattern) && file.find("..") == std::string::npos;
}

bool validRunId(const std::string& id) {
    static const std::regex pattern("^[0-9]{8}T[0-9]{6}Z-[0-9a-f]{8}$");
    return std::regex_match(id, pattern);
}

std::string newRunId(int64_t epochMs, uint32_t random) {
    const std::time_t seconds = static_cast<std::time_t>(epochMs / 1000);
    std::tm utc {};
    ::gmtime_r(&seconds, &utc);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc);
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "-%08x", static_cast<unsigned>(random));
    return std::string(stamp) + suffix;
}

std::string sanitizeUtf8(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    const auto* bytes = reinterpret_cast<const unsigned char*>(value.data());
    const size_t size = value.size();
    size_t i = 0;
    while (i < size) {
        const unsigned char lead = bytes[i];
        size_t length = 0;
        uint32_t minimum = 0;
        if (lead < 0x80) {
            out.push_back(static_cast<char>(lead));
            ++i;
            continue;
        } else if ((lead & 0xE0) == 0xC0) {
            length = 2;
            minimum = 0x80;
        } else if ((lead & 0xF0) == 0xE0) {
            length = 3;
            minimum = 0x800;
        } else if ((lead & 0xF8) == 0xF0) {
            length = 4;
            minimum = 0x10000;
        }
        bool ok = length > 0 && i + length <= size;
        uint32_t codePoint = ok ? (lead & (0xFF >> (length + 1))) : 0;
        for (size_t k = 1; ok && k < length; ++k) {
            if ((bytes[i + k] & 0xC0) != 0x80) {
                ok = false;
            } else {
                codePoint = (codePoint << 6) | (bytes[i + k] & 0x3F);
            }
        }
        ok = ok && codePoint >= minimum && codePoint <= 0x10FFFF && (codePoint < 0xD800 || codePoint > 0xDFFF);
        if (ok) {
            out.append(value, i, length);
            i += length;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
        }
    }
    return out;
}

bool parseAllowlist(const Json& document, std::vector<Playbook>& out, std::string& error) {
    out.clear();
    if (!document.is_object() || !document.contains("playbooks") || !document["playbooks"].is_object()) {
        error = "the allowlist needs a \"playbooks\" object";
        return false;
    }
    const Json& playbooks = document["playbooks"];
    if (playbooks.size() > kMaxAllowlistPlaybooks) {
        error = "the allowlist names more than 64 playbooks";
        return false;
    }
    for (auto it = playbooks.begin(); it != playbooks.end(); ++it) {
        const std::string name = it.key();
        const Json& entry = it.value();
        if (!validPlaybookName(name)) {
            error = "invalid playbook name: " + sanitizeUtf8(name);
            return false;
        }
        if (!entry.is_object() || !entry.contains("file") || !entry["file"].is_string()
            || !validPlaybookFile(entry["file"].get<std::string>())) {
            error = "playbook " + name + " needs \"file\": a .yml file name with no path";
            return false;
        }
        Playbook playbook;
        playbook.name = name;
        playbook.file = entry["file"].get<std::string>();
        if (entry.contains("description") && entry["description"].is_string()) {
            playbook.description = sanitizeUtf8(entry["description"].get<std::string>()).substr(0, 300);
        }
        out.push_back(std::move(playbook));
    }
    std::sort(out.begin(), out.end(), [](const Playbook& a, const Playbook& b) { return a.name < b.name; });
    return true;
}

Queue::Queue(Config config) : config_(std::move(config)) {}

std::string Queue::queueDir() const { return config_.spoolDir + "/queue"; }
std::string Queue::runsDir() const { return config_.spoolDir + "/runs"; }

const Playbook* Queue::find(const std::string& name) const {
    for (const auto& playbook : config_.playbooks) {
        if (playbook.name == name) return &playbook;
    }
    return nullptr;
}

Response Queue::playbooks() const {
    Json list = Json::array();
    for (const auto& playbook : config_.playbooks) {
        list.push_back({{"name", playbook.name}, {"file", playbook.file}, {"description", playbook.description}});
    }
    return {200,
            {{"success", true},
             {"message", "Deploy playbooks retrieved."},
             {"data", {{"enabled", config_.enabled}, {"playbooks", list}}}}};
}

Response Queue::submit(const Json& request, const std::string& requester, int64_t nowMs, uint32_t random) const {
    if (!config_.enabled) return error(503, "Deploys are disabled (NMC_DEPLOY_ENABLED is not true).");
    if (!request.is_object()) return error(400, "Request body must be a JSON object.");
    for (auto it = request.begin(); it != request.end(); ++it) {
        if (it.key() != "playbook" && it.key() != "apply") {
            return error(400, "Unknown field: " + sanitizeUtf8(it.key()) + " (allowed: playbook, apply).");
        }
    }
    if (!request.contains("playbook") || !request["playbook"].is_string()) {
        return error(400, "playbook is required.");
    }
    const std::string name = request["playbook"].get<std::string>();
    const Playbook* playbook = validPlaybookName(name) ? find(name) : nullptr;
    if (!playbook) return error(404, "No such playbook in the allowlist: " + sanitizeUtf8(name));
    bool apply = false;
    if (request.contains("apply")) {
        if (!request["apply"].is_boolean()) return error(400, "apply must be true or false.");
        apply = request["apply"].get<bool>();
    }

    if (!isDirectory(queueDir())) return error(503, "The deploy queue " + queueDir() + " is missing.");
    size_t queued = 0;
    for (const auto& entry : entries(queueDir())) {
        if (entry.size() > 5 && entry.compare(entry.size() - 5, 5, ".json") == 0 && entry[0] != '.') ++queued;
    }
    if (queued >= config_.maxQueued) return error(429, "The deploy queue is full; wait for the queued runs.");

    const std::string id = newRunId(nowMs, random);
    const Json body = {{"id", id},
                       {"playbook", playbook->name},
                       {"file", playbook->file},
                       {"check", !apply},
                       {"requested_by", sanitizeUtf8(requester).substr(0, 200)},
                       {"requested_at_ms", nowMs},
                       {"source", "nmc-server"}};
    const std::string text = body.dump() + "\n";
    const std::string temporary = queueDir() + "/." + id + ".tmp";
    const std::string target = queueDir() + "/" + id + ".json";
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0640);
    if (fd < 0) return error(500, "Cannot write to the deploy queue.");
    size_t written = 0;
    while (written < text.size()) {
        const ssize_t count = ::write(fd, text.data() + written, text.size() - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        written += static_cast<size_t>(count);
    }
    const bool complete = written == text.size() && ::fsync(fd) == 0;
    ::close(fd);
    if (!complete || ::rename(temporary.c_str(), target.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return error(500, "Cannot write to the deploy queue.");
    }
    return {202,
            {{"success", true},
             {"message", apply ? "Deploy queued." : "Rehearsal (--check --diff) queued; send apply=true to deploy."},
             {"data", {{"id", id}, {"playbook", playbook->name}, {"check", !apply}, {"state", "queued"}}}}};
}

Response Queue::runs(size_t limit) const {
    std::map<std::string, Json, std::greater<>> found;
    for (const auto& entry : entries(queueDir())) {
        if (entry.size() <= 5 || entry.compare(entry.size() - 5, 5, ".json") != 0) continue;
        const std::string id = entry.substr(0, entry.size() - 5);
        if (!validRunId(id)) continue;
        Json request = readJsonObject(queueDir() + "/" + entry);
        Json item = publicStatus(request);
        item["id"] = id;
        item["state"] = "queued";
        found[id] = item;
    }
    for (const auto& id : entries(runsDir())) {
        if (!validRunId(id) || !isDirectory(runsDir() + "/" + id)) continue;
        Json status = readJsonObject(runsDir() + "/" + id + "/status.json");
        Json item = status.is_object() ? publicStatus(status) : Json::object();
        item["id"] = id;
        if (!item.contains("state")) item["state"] = "accepted";
        found[id] = item;
    }
    Json list = Json::array();
    for (const auto& [id, item] : found) {
        if (list.size() >= limit) break;
        list.push_back(item);
    }
    return {200, {{"success", true}, {"message", "Deploy runs retrieved."}, {"data", {{"runs", list}}}}};
}

Response Queue::run(const std::string& id) const {
    if (!validRunId(id)) return error(400, "Invalid run id.");
    const std::string runDir = runsDir() + "/" + id;
    if (isDirectory(runDir)) {
        Json status = readJsonObject(runDir + "/status.json");
        Json item = status.is_object() ? publicStatus(status) : Json::object();
        item["id"] = id;
        if (!item.contains("state")) item["state"] = "accepted";
        return {200, {{"success", true}, {"message", "Deploy run retrieved."}, {"data", item}}};
    }
    Json request = readJsonObject(queueDir() + "/" + id + ".json");
    if (request.is_object()) {
        Json item = publicStatus(request);
        item["id"] = id;
        item["state"] = "queued";
        return {200, {{"success", true}, {"message", "Deploy run retrieved."}, {"data", item}}};
    }
    return error(404, "No such deploy run.");
}

Response Queue::log(const std::string& id, size_t maxBytes) const {
    if (!validRunId(id)) return error(400, "Invalid run id.");
    std::string content;
    bool truncated = false;
    if (!readFile(runsDir() + "/" + id + "/log.txt", maxBytes, true, content, truncated)) {
        return error(404, "No log for this run yet.");
    }
    if (truncated) {
        // Start on a whole line, and on a whole code point.
        const auto newline = content.find('\n');
        if (newline != std::string::npos && newline + 1 < content.size()) content.erase(0, newline + 1);
    }
    return {200,
            {{"success", true},
             {"message", "Deploy log retrieved."},
             {"data", {{"id", id}, {"truncated", truncated}, {"log", sanitizeUtf8(content)}}}}};
}

} // namespace NMC::Server::DeployRuns
