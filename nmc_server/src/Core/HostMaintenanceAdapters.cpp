// HostMaintenanceAdapters.cpp
// Estate ports for the host maintenance engine. See HostMaintenanceAdapters.h.
#include "HostMaintenanceAdapters.h"

#include <algorithm>
#include <utility>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <regex>
#include <spawn.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace NMC::Server::HostMaintenance {
namespace {

// flock's exit code when the host lock is busy (EX_TEMPFAIL). None of the
// locked commands (systemctl, apt-get) exits with it on its own.
constexpr int kLockBusyExit = 75;

// The last at most @p maximum bytes, valid UTF-8, cut on a code-point
// boundary, with control characters (other than newlines) blanked.
std::string boundedText(const std::string& value, size_t maximum = 400) {
    std::string text = tailUtf8(sanitizeUtf8(value), maximum);
    for (char& ch : text) {
        if (static_cast<unsigned char>(ch) < 0x20 && ch != '\n') ch = ' ';
    }
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
    return text;
}

std::string firstLine(const std::string& value) {
    const auto end = value.find('\n');
    return boundedText(end == std::string::npos ? value : value.substr(0, end));
}

bool absolutePath(const std::string& value) {
    return !value.empty() && value.front() == '/' && value.find('\0') == std::string::npos && value.size() < 1024;
}

std::string readString(const Json& object, const char* key, const std::string& fallback) {
    if (!object.is_object() || !object.contains(key) || !object[key].is_string()) return fallback;
    return object[key].get<std::string>();
}

Json parseEvidence(const std::string& raw) {
    const std::string out = sanitizeUtf8(raw);
    const auto start = out.find('{');
    if (start != std::string::npos) {
        Json parsed = Json::parse(out.substr(start), nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) {
            if (safeDump(parsed).size() > 16384) return Json{{"truncated", true}};
            return parsed;
        }
    }
    if (out.empty()) return Json::object();
    return Json{{"output", boundedText(out)}};
}

bool lockBusy(const ProcessResult& result) {
    return !result.spawnFailed && !result.timedOut && result.exitCode == kLockBusyExit;
}

std::string why(const ProcessResult& result) {
    if (result.spawnFailed) return "the command could not be started";
    if (result.timedOut) return "the command timed out";
    std::string text = firstLine(result.err.empty() ? result.out : result.err);
    return "exit " + std::to_string(result.exitCode) + (text.empty() ? "" : ": " + text);
}

std::string addressHost(std::string value) {
    const auto scheme = value.find("://");
    if (scheme != std::string::npos) value = value.substr(scheme + 3);
    if (!value.empty() && value.front() == '[') {
        const auto end = value.find(']');
        return end == std::string::npos ? value : value.substr(1, end - 1);
    }
    const auto slash = value.find('/');
    if (slash != std::string::npos) value = value.substr(0, slash);
    if (std::count(value.begin(), value.end(), ':') == 1) value = value.substr(0, value.find(':'));
    return value;
}

bool runsAarnnHost(const HostConfig& host) {
    return !host.aarnnNodeIds.empty()
           || std::find(host.services.begin(), host.services.end(), "aarnn-node") != host.services.end();
}

// One line naming the units the wrapper reported as not done.
std::string unitDetail(const Json& evidence) {
    if (!evidence.is_object() || !evidence.contains("units") || !evidence["units"].is_array()) return {};
    std::string text;
    for (const auto& unit : evidence["units"]) {
        if (!unit.is_object()) continue;
        const int code = unit.value("exit", 0);
        if (code == 0) continue;
        text += (text.empty() ? "" : ", ") + unit.value("unit", std::string{"?"}) + " " + unit.value("result", std::string{"?"});
        const std::string reason = unit.value("reason", std::string{});
        if (!reason.empty()) text += " (" + boundedText(reason, 160) + ")";
        if (text.size() > 600) break;
    }
    return text.empty() ? std::string{} : ": " + boundedText(text, 700);
}

bool readWrapperVerb(const Json& wrapper, const char* key, WrapperVerb& verb, std::string& error) {
    if (!wrapper.is_object() || !wrapper.contains(key)) return true;
    const Json& value = wrapper[key];
    if (!value.is_array() || value.empty() || value.size() > 8) {
        error = std::string("host_wrapper.") + key + " must be a non-empty array of at most 8 arguments";
        return false;
    }
    WrapperVerb parsed;
    static const std::regex safe(R"(^[A-Za-z0-9][A-Za-z0-9._:=-]{0,63}$|^--[A-Za-z0-9][A-Za-z0-9._:=-]{0,62}$)");
    for (const Json& item : value) {
        if (!item.is_string() || !std::regex_match(item.get<std::string>(), safe)) {
            error = std::string("host_wrapper.") + key + " arguments must be simple safe tokens";
            return false;
        }
        parsed.args.push_back(item.get<std::string>());
    }
    verb = std::move(parsed);
    return true;
}

} // namespace

ProcessResult runProcess(const std::vector<std::string>& argv,
                         int64_t timeoutMs,
                         const std::vector<std::string>& extraEnv,
                         size_t maxOutputBytes) {
    ProcessResult result;
    if (argv.empty() || !absolutePath(argv.front())) {
        result.spawnFailed = true;
        result.err = "executable must be an absolute path";
        return result;
    }
    int outPipe[2];
    int errPipe[2];
    if (::pipe2(outPipe, O_CLOEXEC) != 0) {
        result.spawnFailed = true;
        return result;
    }
    if (::pipe2(errPipe, O_CLOEXEC) != 0) {
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        result.spawnFailed = true;
        return result;
    }
    std::vector<std::string> argStorage = argv;
    std::vector<char*> args;
    for (auto& item : argStorage) args.push_back(item.data());
    args.push_back(nullptr);
    std::vector<std::string> envStorage{"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "LANG=C.UTF-8", "LC_ALL=C.UTF-8"};
    if (const char* home = std::getenv("HOME")) envStorage.push_back(std::string("HOME=") + home);
    for (const auto& item : extraEnv) envStorage.push_back(item);
    std::vector<char*> env;
    for (auto& item : envStorage) env.push_back(item.data());
    env.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    ::posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions, errPipe[1], STDERR_FILENO);
    // Its own process group: a timeout kills the command and what it started.
    posix_spawnattr_t attributes;
    ::posix_spawnattr_init(&attributes);
    ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    ::posix_spawnattr_setpgroup(&attributes, 0);
    pid_t child = -1;
    const int spawnError = ::posix_spawn(&child, argStorage.front().c_str(), &actions, &attributes, args.data(), env.data());
    ::posix_spawnattr_destroy(&attributes);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(outPipe[1]);
    ::close(errPipe[1]);
    if (spawnError != 0) {
        ::close(outPipe[0]);
        ::close(errPipe[0]);
        result.spawnFailed = true;
        result.err = "spawn failed";
        return result;
    }
    for (int fd : {outPipe[0], errPipe[0]}) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    // Once the command has exited, its output is read for a short grace only:
    // a descendant that keeps the pipes open does not make it a timeout.
    constexpr auto kDrainGrace = std::chrono::milliseconds(2000);
    std::chrono::steady_clock::time_point drainUntil{};
    bool outOpen = true;
    bool errOpen = true;
    bool exited = false;
    int status = 0;
    std::array<char, 8192> buffer{};
    while (outOpen || errOpen || !exited) {
        const auto current = std::chrono::steady_clock::now();
        if (!exited && current >= deadline) {
            // Not reaped yet, so the group id is still this command's.
            result.timedOut = true;
            ::kill(-child, SIGKILL);
            ::kill(child, SIGKILL);
            break;
        }
        if (exited && current >= drainUntil) break;  // never signal a reaped pid
        const auto until = exited ? drainUntil : deadline;
        const auto remaining = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(until - current).count());
        struct pollfd fds[2] = {{outOpen ? outPipe[0] : -1, POLLIN, 0}, {errOpen ? errPipe[0] : -1, POLLIN, 0}};
        ::poll(fds, 2, static_cast<int>(std::min<int64_t>(remaining, 200)));
        for (int index = 0; index < 2; ++index) {
            bool& open = index == 0 ? outOpen : errOpen;
            std::string& target = index == 0 ? result.out : result.err;
            if (!open || fds[index].revents == 0) continue;
            while (true) {
                const ssize_t count = ::read(fds[index].fd, buffer.data(), buffer.size());
                if (count > 0) {
                    const size_t room = target.size() < maxOutputBytes ? maxOutputBytes - target.size() : 0;
                    target.append(buffer.data(), std::min<size_t>(room, static_cast<size_t>(count)));
                    if (static_cast<size_t>(count) > room) result.truncated = true;
                    continue;
                }
                if (count == 0 || (errno != EAGAIN && errno != EINTR)) open = false;
                break;
            }
        }
        if (!exited && ::waitpid(child, &status, WNOHANG) == child) {
            exited = true;
            drainUntil = std::min(deadline, std::chrono::steady_clock::now() + kDrainGrace);
            if (drainUntil <= std::chrono::steady_clock::now()) drainUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        }
    }
    if (!exited) ::waitpid(child, &status, 0);
    ::close(outPipe[0]);
    ::close(errPipe[0]);
    if (!result.timedOut && WIFEXITED(status)) result.exitCode = WEXITSTATUS(status);
    result.out = sanitizeUtf8(result.out);
    result.err = sanitizeUtf8(result.err);
    return result;
}

std::string remoteQuote(const std::string& value) {
    static const std::regex plain(R"(^[A-Za-z0-9@%+=:,./_-]+$)");
    if (!value.empty() && std::regex_match(value, plain)) return value;
    std::string quoted = "'";
    for (char ch : value) {
        if (ch == '\'') quoted += "'\\''";
        else quoted.push_back(ch);
    }
    return quoted + "'";
}

bool parseAdapterConfig(const Json& document, AdapterConfig& out, std::string& error) {
    AdapterConfig config;
    if (!document.is_object()) {
        error = "host maintenance configuration must be a JSON object";
        return false;
    }
    const Json ssh = document.value("ssh", Json::object());
    const Json wrapper = document.value("host_wrapper", Json::object());
    const Json slurm = document.value("slurm", Json::object());
    const Json kubernetes = document.value("kubernetes", Json::object());
    if (!ssh.is_object() || !wrapper.is_object() || !slurm.is_object() || !kubernetes.is_object()) {
        error = "ssh, host_wrapper, slurm and kubernetes must be objects";
        return false;
    }
    config.sshPath = readString(ssh, "path", config.sshPath);
    config.sshUser = readString(ssh, "user", config.sshUser);
    config.sshIdentityFile = readString(ssh, "identity_file", config.sshIdentityFile);
    config.sshKnownHostsFile = readString(ssh, "known_hosts_file", config.sshKnownHostsFile);
    if (ssh.contains("connect_timeout_seconds")) {
        if (!ssh["connect_timeout_seconds"].is_number_integer() || ssh["connect_timeout_seconds"].get<int>() < 1
            || ssh["connect_timeout_seconds"].get<int>() > 120) {
            error = "ssh.connect_timeout_seconds must be from 1 to 120";
            return false;
        }
        config.sshConnectTimeoutSeconds = ssh["connect_timeout_seconds"].get<int>();
    }
    if (ssh.contains("use_sudo")) {
        if (!ssh["use_sudo"].is_boolean()) {
            error = "ssh.use_sudo must be a boolean";
            return false;
        }
        config.useSudo = ssh["use_sudo"].get<bool>();
    }
    static const std::regex user(R"(^[a-z_][a-z0-9_-]{0,31}$)");
    if (!absolutePath(config.sshPath) || !std::regex_match(config.sshUser, user)
        || (!config.sshIdentityFile.empty() && !absolutePath(config.sshIdentityFile))
        || (!config.sshKnownHostsFile.empty() && !absolutePath(config.sshKnownHostsFile))) {
        error = "ssh.path, identity_file and known_hosts_file must be absolute paths and ssh.user a valid user name";
        return false;
    }
    config.hostWrapperPath = readString(wrapper, "path", config.hostWrapperPath);
    config.serviceHookPath = readString(wrapper, "service_hook_path", config.serviceHookPath);
    if (!absolutePath(config.hostWrapperPath) || !absolutePath(config.serviceHookPath)
        || !readWrapperVerb(wrapper, "drain", config.wrapperDrain, error)
        || !readWrapperVerb(wrapper, "drained", config.wrapperDrained, error)
        || !readWrapperVerb(wrapper, "undrain", config.wrapperUndrain, error)
        || !readWrapperVerb(wrapper, "status", config.wrapperStatus, error)) {
        if (error.empty()) error = "host_wrapper.path and service_hook_path must be absolute paths";
        return false;
    }
    config.flockPath = readString(wrapper, "flock_path", config.flockPath);
    config.hostLockFile = readString(wrapper, "lock_file", config.hostLockFile);
    if (!absolutePath(config.flockPath) || !absolutePath(config.hostLockFile)) {
        error = "host_wrapper.flock_path and lock_file must be absolute paths";
        return false;
    }
    if (wrapper.contains("timeout_seconds")) {
        if (!wrapper["timeout_seconds"].is_number_integer() || wrapper["timeout_seconds"].get<int>() < 10
            || wrapper["timeout_seconds"].get<int>() > 7200) {
            error = "host_wrapper.timeout_seconds must be from 10 to 7200";
            return false;
        }
        config.wrapperTimeoutMs = wrapper["timeout_seconds"].get<int64_t>() * 1000;
    }
    for (const auto& [key, target] : {std::pair<const char*, std::vector<int>*>{"pending_exit_codes", &config.wrapperPendingExitCodes},
                                      std::pair<const char*, std::vector<int>*>{"refused_exit_codes", &config.wrapperRefusedExitCodes}}) {
        if (!wrapper.contains(key)) continue;
        const Json& codes = wrapper[key];
        if (!codes.is_array() || codes.size() > 16) {
            error = std::string("host_wrapper.") + key + " must be an array of at most 16 exit codes";
            return false;
        }
        target->clear();
        for (const Json& code : codes) {
            // 0 is success and 255 is ssh's own failure: neither is configurable.
            if (!code.is_number_integer() || code.get<int>() < 1 || code.get<int>() > 254) {
                error = std::string("host_wrapper.") + key + " must be integers from 1 to 254";
                return false;
            }
            target->push_back(code.get<int>());
        }
    }
    for (int code : config.wrapperRefusedExitCodes) {
        if (std::find(config.wrapperPendingExitCodes.begin(), config.wrapperPendingExitCodes.end(), code)
            != config.wrapperPendingExitCodes.end()) {
            error = "host_wrapper.pending_exit_codes and refused_exit_codes must not overlap";
            return false;
        }
    }
    config.slurmVia = readString(slurm, "via", config.slurmVia);
    config.slurmControllerAddress = readString(slurm, "controller_address", config.slurmControllerAddress);
    config.scontrolPath = readString(slurm, "scontrol", config.scontrolPath);
    if ((config.slurmVia != "ssh" && config.slurmVia != "local") || !absolutePath(config.scontrolPath)) {
        error = "slurm.via must be ssh or local and slurm.scontrol an absolute path";
        return false;
    }
    if (slurm.contains("controller_port")) {
        if (!slurm["controller_port"].is_number_integer() || slurm["controller_port"].get<int>() < 1
            || slurm["controller_port"].get<int>() > 65535) {
            error = "slurm.controller_port must be from 1 to 65535";
            return false;
        }
        config.slurmControllerPort = slurm["controller_port"].get<int>();
    }
    config.kubectlPath = readString(kubernetes, "kubectl", config.kubectlPath);
    config.kubeconfig = readString(kubernetes, "kubeconfig", config.kubeconfig);
    config.kubeContext = readString(kubernetes, "context", config.kubeContext);
    if (!absolutePath(config.kubectlPath) || (!config.kubeconfig.empty() && !absolutePath(config.kubeconfig))) {
        error = "kubernetes.kubectl and kubeconfig must be absolute paths";
        return false;
    }
    static const std::regex context(R"(^[A-Za-z0-9][A-Za-z0-9._@:-]{0,127}$)");
    if (!config.kubeContext.empty() && !std::regex_match(config.kubeContext, context)) {
        error = "kubernetes.context must be a simple context name";
        return false;
    }
    if (kubernetes.contains("drain_timeout_seconds")) {
        if (!kubernetes["drain_timeout_seconds"].is_number_integer() || kubernetes["drain_timeout_seconds"].get<int>() < 30
            || kubernetes["drain_timeout_seconds"].get<int>() > 3600) {
            error = "kubernetes.drain_timeout_seconds must be from 30 to 3600";
            return false;
        }
        config.k8sDrainTimeoutSeconds = kubernetes["drain_timeout_seconds"].get<int64_t>();
    }
    if (kubernetes.contains("delete_emptydir_data")) {
        if (!kubernetes["delete_emptydir_data"].is_boolean()) {
            error = "kubernetes.delete_emptydir_data must be a boolean";
            return false;
        }
        config.k8sDeleteEmptyDirData = kubernetes["delete_emptydir_data"].get<bool>();
    }
    const Json timeouts = document.value("timeouts", Json::object());
    if (timeouts.is_object() && timeouts.contains("upgrade_seconds")) {
        if (!timeouts["upgrade_seconds"].is_number_integer() || timeouts["upgrade_seconds"].get<int>() < 60
            || timeouts["upgrade_seconds"].get<int>() > 14400) {
            error = "timeouts.upgrade_seconds must be from 60 to 14400";
            return false;
        }
        config.upgradeTimeoutMs = timeouts["upgrade_seconds"].get<int64_t>() * 1000;
    }
    config.traceyAgentPrefix = readString(document, "tracey_agent_prefix", config.traceyAgentPrefix);
    out = std::move(config);
    return true;
}

EstatePorts::EstatePorts(AdapterConfig config, Callbacks callbacks)
    : config_(std::move(config)), callbacks_(std::move(callbacks)) {}

std::vector<std::string> EstatePorts::sshArgv(const std::string& address, int port, const std::vector<std::string>& remote) const {
    std::string command;
    for (const auto& token : remote) command += (command.empty() ? "" : " ") + remoteQuote(token);
    return {config_.sshPath, "-F", "/dev/null",
            "-o", "BatchMode=yes",
            "-o", "StrictHostKeyChecking=yes",
            "-o", "UserKnownHostsFile=" + config_.sshKnownHostsFile,
            "-o", "GlobalKnownHostsFile=/dev/null",
            "-o", "IdentitiesOnly=yes",
            "-o", "ConnectTimeout=" + std::to_string(config_.sshConnectTimeoutSeconds),
            "-o", "ServerAliveInterval=15",
            "-o", "ServerAliveCountMax=3",
            "-o", "LogLevel=ERROR",
            "-i", config_.sshIdentityFile,
            "-p", std::to_string(port),
            "-l", config_.sshUser,
            "--", address, command};
}

std::vector<std::string> EstatePorts::locked(const std::vector<std::string>& command) const {
    std::vector<std::string> wrapped{config_.flockPath, "-n", "-E", std::to_string(kLockBusyExit), config_.hostLockFile};
    wrapped.insert(wrapped.end(), command.begin(), command.end());
    return wrapped;
}

std::vector<std::string> EstatePorts::sudo(std::vector<std::string> command) const {
    if (!config_.useSudo) return command;
    command.insert(command.begin(), {"/usr/bin/sudo", "-n"});
    return command;
}

ProcessResult EstatePorts::remote(const HostConfig& host, const std::vector<std::string>& command, int64_t timeoutMs) const {
    if (config_.sshIdentityFile.empty() || config_.sshKnownHostsFile.empty()) {
        ProcessResult result;
        result.spawnFailed = true;
        result.err = "ssh.identity_file and ssh.known_hosts_file must be configured to reach hosts";
        return result;
    }
    return runProcess(sshArgv(host.address, host.sshPort, command), timeoutMs);
}

StepResult EstatePorts::wrapper(const HostConfig& host, const WrapperVerb& verb, bool force) const {
    // Options precede the action: swarmhpc-host-maintenance [--force] <verb>.
    std::vector<std::string> command{config_.hostWrapperPath};
    if (force) command.push_back("--force");
    command.insert(command.end(), verb.args.begin(), verb.args.end());
    const ProcessResult result = remote(host, sudo(command), config_.wrapperTimeoutMs);
    Json evidence = parseEvidence(result.out);
    evidence["exit_code"] = result.exitCode;
    if (result.spawnFailed) return StepResult::failed("ssh could not be started: " + result.err, evidence);
    if (result.timedOut) return StepResult::pending("the host wrapper did not answer in time", evidence);
    if (result.exitCode == 255) return StepResult::pending("the host is unreachable over ssh: " + why(result), evidence);
    const std::string summary = evidence.is_object() && evidence.contains("result") && evidence["result"].is_string()
                                        ? evidence["result"].get<std::string>()
                                        : std::string{};
    if (result.exitCode == 0) return StepResult::ok(summary.empty() ? firstLine(result.out) : summary, evidence);
    const auto listed = [&](const std::vector<int>& codes) {
        return std::find(codes.begin(), codes.end(), result.exitCode) != codes.end();
    };
    if (listed(config_.wrapperRefusedExitCodes)) {
        return StepResult::refused("the host wrapper reports " + (summary.empty() ? "exit " + std::to_string(result.exitCode) : summary)
                                           + unitDetail(evidence),
                                   evidence);
    }
    if (listed(config_.wrapperPendingExitCodes)) {
        return StepResult::pending("the host wrapper reports " + (summary.empty() ? "exit " + std::to_string(result.exitCode) : summary)
                                           + unitDetail(evidence),
                                   evidence);
    }
    return StepResult::failed("the host wrapper reports " + (summary.empty() ? why(result) : summary + " (exit " + std::to_string(result.exitCode) + ")")
                                      + unitDetail(evidence),
                              evidence);
}

ProcessResult EstatePorts::scontrol(const std::vector<std::string>& args, bool privileged) const {
    std::vector<std::string> command{config_.scontrolPath};
    command.insert(command.end(), args.begin(), args.end());
    if (privileged) command = sudo(command);
    if (config_.slurmVia == "local") return runProcess(command, 30000);
    if (config_.slurmControllerAddress.empty() || config_.sshIdentityFile.empty() || config_.sshKnownHostsFile.empty()) {
        ProcessResult result;
        result.spawnFailed = true;
        result.err = "slurm.controller_address and the ssh key must be configured";
        return result;
    }
    return runProcess(sshArgv(config_.slurmControllerAddress, config_.slurmControllerPort, command), 30000);
}

StepResult EstatePorts::slurmNodeState(const HostConfig& host, std::string& state, std::string& reason) const {
    const ProcessResult result = scontrol({"show", "node", host.slurmNode, "--oneliner"}, false);
    if (result.spawnFailed || result.timedOut || result.exitCode != 0) {
        return StepResult::failed("scontrol show node " + host.slurmNode + " failed: " + why(result));
    }
    const std::string& text = result.out;
    const auto statePos = text.find(" State=");
    if (statePos == std::string::npos) return StepResult::failed("scontrol output has no State field");
    const auto stateEnd = text.find(' ', statePos + 7);
    state = text.substr(statePos + 7, stateEnd == std::string::npos ? std::string::npos : stateEnd - statePos - 7);
    reason.clear();
    const auto reasonPos = text.find(" Reason=");
    if (reasonPos != std::string::npos) {
        reason = text.substr(reasonPos + 8);
        const auto end = reason.find_first_of("[\n");
        if (end != std::string::npos) reason = reason.substr(0, end);
        while (!reason.empty() && reason.back() == ' ') reason.pop_back();
    }
    return StepResult::ok(state, Json{{"state", state}, {"reason", boundedText(reason, 200)}});
}

namespace {
bool hasFlag(const std::string& state, const std::string& flag) {
    std::stringstream stream(state);
    std::string token;
    while (std::getline(stream, token, '+')) {
        if (token == flag) return true;
    }
    return false;
}
} // namespace

StepResult EstatePorts::slurmCordon(const HostConfig& host, const std::string& reason) {
    std::string state;
    std::string current;
    const StepResult read = slurmNodeState(host, state, current);
    if (!read.isOk()) return read;
    if (hasFlag(state, "DRAIN")) {
        if (current.rfind(reason, 0) == 0) return StepResult::ok("already drained for this maintenance", read.evidence);
        Json evidence = read.evidence;
        evidence["pre_existing"] = true;
        return StepResult::ok("already drained by someone else: " + boundedText(current, 200), evidence);
    }
    const ProcessResult result = scontrol({"update", "NodeName=" + host.slurmNode, "State=DRAIN", "Reason=" + reason}, true);
    if (result.spawnFailed || result.timedOut || result.exitCode != 0) {
        return StepResult::failed("scontrol update State=DRAIN failed: " + why(result));
    }
    return StepResult::ok("drained with reason " + reason);
}

StepResult EstatePorts::slurmDrained(const HostConfig& host) {
    std::string state;
    std::string reason;
    const StepResult read = slurmNodeState(host, state, reason);
    if (!read.isOk()) return StepResult::pending(read.detail);
    if (!hasFlag(state, "DRAIN")) return StepResult::failed("the node is no longer drained (State=" + state + ")", read.evidence);
    const std::string base = state.substr(0, state.find('+'));
    const bool busy = base == "ALLOCATED" || base == "MIXED" || base == "COMPLETING" || hasFlag(state, "COMPLETING");
    return busy ? StepResult::pending("jobs still run (State=" + state + ")", read.evidence)
                : StepResult::ok("no job runs (State=" + state + ")", read.evidence);
}

StepResult EstatePorts::slurmRelease(const HostConfig& host, const std::string& reason) {
    std::string state;
    std::string current;
    const StepResult read = slurmNodeState(host, state, current);
    if (!read.isOk()) return read;
    if (!hasFlag(state, "DRAIN")) return StepResult::ok("already resumed (State=" + state + ")", read.evidence);
    if (current.rfind(reason, 0) != 0) {
        return StepResult::ok("left drained: the drain reason now belongs to someone else (" + boundedText(current, 200) + ")", read.evidence);
    }
    const ProcessResult result = scontrol({"update", "NodeName=" + host.slurmNode, "State=RESUME"}, true);
    if (result.spawnFailed || result.timedOut || result.exitCode != 0) {
        return StepResult::failed("scontrol update State=RESUME failed: " + why(result));
    }
    return StepResult::ok("resumed");
}

std::vector<std::string> EstatePorts::kubectl(const std::vector<std::string>& args) const {
    std::vector<std::string> command{config_.kubectlPath};
    if (!config_.kubeconfig.empty()) command.insert(command.end(), {"--kubeconfig", config_.kubeconfig});
    if (!config_.kubeContext.empty()) command.insert(command.end(), {"--context", config_.kubeContext});
    command.push_back("--request-timeout=20s");
    command.insert(command.end(), args.begin(), args.end());
    return command;
}

namespace {
std::vector<std::string> kubeEnvironment(const AdapterConfig& config) {
    if (!config.kubeconfig.empty()) return {};
    for (const char* name : {"KUBECONFIG", "NMC_KUBECONFIG"}) {
        const char* value = std::getenv(name);
        if (value && *value) return {std::string("KUBECONFIG=") + value};
    }
    return {};
}
} // namespace

StepResult EstatePorts::k8sNodeUnschedulable(const HostConfig& host) {
    const ProcessResult read = runProcess(kubectl({"get", "node", host.k8sNode, "-o", "jsonpath={.spec.unschedulable}"}), 30000,
                                          kubeEnvironment(config_));
    if (read.spawnFailed || read.timedOut || read.exitCode != 0) return StepResult::failed("kubectl get node failed: " + why(read));
    const bool unschedulable = read.out.find("true") != std::string::npos;
    return StepResult::ok(unschedulable ? "already unschedulable" : "schedulable", Json{{"unschedulable", unschedulable}});
}

StepResult EstatePorts::k8sCordon(const HostConfig& host) {
    const ProcessResult result = runProcess(kubectl({"cordon", host.k8sNode}), 30000, kubeEnvironment(config_));
    if (result.spawnFailed || result.timedOut || result.exitCode != 0) return StepResult::failed("kubectl cordon failed: " + why(result));
    return StepResult::ok("cordoned");
}

StepResult EstatePorts::k8sDrain(const HostConfig& host) {
    std::vector<std::string> args{"drain", host.k8sNode, "--ignore-daemonsets",
                                  "--timeout=" + std::to_string(config_.k8sDrainTimeoutSeconds) + "s"};
    if (config_.k8sDeleteEmptyDirData) args.push_back("--delete-emptydir-data");
    const ProcessResult result = runProcess(kubectl(args), config_.k8sDrainTimeoutSeconds * 1000 + 60000, kubeEnvironment(config_));
    if (result.exitCode == 0) return StepResult::ok("drained");
    if (result.spawnFailed) return StepResult::failed("kubectl could not be started");
    if (result.err.find("cannot delete") != std::string::npos) {
        return StepResult::failed("kubectl drain refused: " + firstLine(result.err));
    }
    return StepResult::pending("kubectl drain incomplete: " + why(result));
}

StepResult EstatePorts::k8sRelease(const HostConfig& host) {
    const ProcessResult result = runProcess(kubectl({"uncordon", host.k8sNode}), 30000, kubeEnvironment(config_));
    if (result.spawnFailed || result.timedOut || result.exitCode != 0) return StepResult::failed("kubectl uncordon failed: " + why(result));
    return StepResult::ok("uncordoned");
}

StepResult EstatePorts::aarnnExclude(const HostConfig&) {
    return StepResult::unsupported("the AARNN orchestrator has no per-node placement exclusion (no cordon/drain RPC)");
}

StepResult EstatePorts::aarnnRelease(const HostConfig&) {
    return StepResult::unsupported("the AARNN orchestrator has no per-node placement exclusion to release");
}

StepResult EstatePorts::aarnnRebalance(const HostConfig&) {
    return StepResult::unsupported("the AARNN orchestrator has no external rebalance request; a worker Join triggers one");
}

bool EstatePorts::nodeOnHost(const Json& node, const HostConfig& host) const {
    if (!node.is_object()) return false;
    const std::string nodeId = readString(node, "node_id", "");
    if (!nodeId.empty() && std::find(host.aarnnNodeIds.begin(), host.aarnnNodeIds.end(), nodeId) != host.aarnnNodeIds.end()) {
        return true;
    }
    const std::string address = readString(node, "address", "");
    return !address.empty() && addressHost(address) == host.address;
}

namespace {
bool orchestratorReadable(const Json& inventory, std::string& detail) {
    const Json orchestrators = inventory.value("orchestrators", Json::array());
    if (!orchestrators.is_array() || orchestrators.empty()) {
        detail = "no AARNN orchestrator is known to Continuum";
        return false;
    }
    for (const auto& item : orchestrators) {
        if (item.value("status_reachable", false) && !item.value("stale", true)) return true;
    }
    detail = "no AARNN orchestrator status is fresh and reachable";
    return false;
}
} // namespace

StepResult EstatePorts::aarnnHostOwnership(const HostConfig& host) {
    if (!callbacks_.aarnnInventory) return StepResult::failed("AARNN inventory is not wired");
    std::string error;
    const Json inventory = callbacks_.aarnnInventory(error);
    std::string detail;
    if (!orchestratorReadable(inventory, detail)) return StepResult::failed(detail + (error.empty() ? "" : " (" + error + ")"));
    std::set<std::string> hostNodes;
    for (const auto& node : inventory.value("nodes", Json::array())) {
        if (nodeOnHost(node, host)) hostNodes.insert(readString(node, "node_id", ""));
    }
    for (const auto& id : host.aarnnNodeIds) hostNodes.insert(id);
    Json owned = Json::array();
    for (const auto& network : inventory.value("networks", Json::array())) {
        for (const auto& entry : network.value("distribution", Json::array())) {
            if (!entry.is_object() || !hostNodes.count(readString(entry, "node_id", ""))) continue;
            const Json layers = entry.value("layers", Json::array());
            if (layers.is_array() && !layers.empty()) {
                owned.push_back({{"network_id", network.value("network_id", Json(nullptr))}, {"node_id", entry["node_id"]}});
            }
        }
    }
    Json nodesOnHost = Json::array();
    for (const auto& id : hostNodes) nodesOnHost.push_back(id);
    Json evidence{{"nodes_on_host", nodesOnHost}, {"networks_owned", owned}};
    if (owned.empty()) return StepResult::ok("no AARNN network has active layers on this host", evidence);
    return StepResult::pending(std::to_string(owned.size()) + " AARNN network(s) still have active layers on this host", evidence);
}

StepResult EstatePorts::aarnnWorkersRemaining(const std::vector<const HostConfig*>& excludedHosts) {
    if (!callbacks_.aarnnInventory) return StepResult::failed("AARNN inventory is not wired");
    std::string error;
    const Json inventory = callbacks_.aarnnInventory(error);
    std::string detail;
    if (!orchestratorReadable(inventory, detail)) return StepResult::failed(detail + (error.empty() ? "" : " (" + error + ")"));
    int remaining = 0;
    int total = 0;
    Json excluded = Json::array();
    for (const auto& node : inventory.value("nodes", Json::array())) {
        if (!node.is_object()) continue;
        total++;
        const bool onExcluded = std::any_of(excludedHosts.begin(), excludedHosts.end(), [&](const HostConfig* host) {
            return host && nodeOnHost(node, *host);
        });
        if (onExcluded) excluded.push_back(readString(node, "node_id", ""));
        else remaining++;
    }
    return StepResult::ok(std::to_string(remaining) + " of " + std::to_string(total) + " AARNN workers remain",
                          Json{{"remaining", remaining}, {"total", total}, {"excluded_nodes", excluded}});
}

StepResult EstatePorts::hostDrain(const HostConfig& host, const std::string&, bool force) {
    return wrapper(host, config_.wrapperDrain, force);
}

StepResult EstatePorts::hostDrained(const HostConfig& host, bool force) {
    // The wrapper stops at the first unit that cannot drain yet; running it
    // again continues, and units already drained return at once. It is
    // drained when a full run returns 0. An AARNN worker that is already
    // stopped is re-checked against the orchestrator on every run.
    return wrapper(host, config_.wrapperDrained, force);
}

StepResult EstatePorts::hostUndrain(const HostConfig& host, bool force) {
    return wrapper(host, config_.wrapperUndrain, force);
}

StepResult EstatePorts::hostHealth(const HostConfig& host) {
    // The host itself: reachable and systemd finished booting. The units'
    // health is the wrapper's undrain, which starts them and waits for it.
    const ProcessResult result = remote(host, {"/usr/bin/systemctl", "is-system-running"}, 30000);
    if (result.spawnFailed) return StepResult::failed("ssh could not be started: " + result.err);
    if (result.timedOut || result.exitCode == 255) return StepResult::pending("the host does not answer over ssh");
    const std::string state = firstLine(result.out);
    const Json evidence{{"system_state", state}};
    if (state == "running" || state == "degraded") return StepResult::ok("systemd reports " + state, evidence);
    return StepResult::pending("systemd reports " + (state.empty() ? why(result) : state), evidence);
}

StepResult EstatePorts::hostBootId(const HostConfig& host) {
    const ProcessResult result = remote(host, {"/usr/bin/cat", "/proc/sys/kernel/random/boot_id"}, 30000);
    static const std::regex uuid(R"(^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$)");
    std::string id = result.out;
    while (!id.empty() && (id.back() == '\n' || id.back() == '\r' || id.back() == ' ')) id.pop_back();
    if (result.exitCode == 0 && std::regex_match(id, uuid)) return StepResult::ok("boot id read", Json{{"boot_id", id}});
    if (result.spawnFailed) return StepResult::failed("ssh could not be started: " + result.err);
    if (result.timedOut || result.exitCode == 255) return StepResult::pending("the host does not answer over ssh");
    return StepResult::failed("the boot id could not be read: " + why(result));
}

StepResult EstatePorts::restartUnits(const HostConfig& host, const std::vector<std::string>& units) {
    std::vector<std::string> command{"/usr/bin/systemctl", "try-restart", "--"};
    command.insert(command.end(), units.begin(), units.end());
    const ProcessResult result = remote(host, sudo(locked(command)), config_.remoteTimeoutMs);
    if (result.exitCode == 0) return StepResult::ok("try-restart completed");
    if (lockBusy(result)) return StepResult::pending("another run holds the host lock", Json{{"lock_busy", true}});
    if (result.spawnFailed) return StepResult::failed("ssh could not be started: " + result.err);
    // The ssh session ended, not necessarily the restart: the next attempt
    // takes the host lock first, so it waits for a run still in flight.
    if (result.timedOut || result.exitCode == 255) {
        return StepResult::pending("no answer from the host; the restart may still run there", Json{{"in_flight", true}});
    }
    return StepResult::failed("systemctl try-restart " + why(result));
}

StepResult EstatePorts::reboot(const HostConfig& host) {
    const ProcessResult result = remote(host, sudo(locked({"/usr/bin/systemctl", "reboot"})), 30000);
    if (result.exitCode == 0) return StepResult::ok("reboot requested");
    if (lockBusy(result)) return StepResult::pending("another run holds the host lock; the reboot did not run", Json{{"lock_busy", true}});
    if (result.spawnFailed) return StepResult::failed("ssh could not be started: " + result.err);
    if (result.timedOut || result.exitCode == 255) return StepResult::pending("the connection closed, as expected while the host reboots");
    return StepResult::failed("systemctl reboot " + why(result));
}

StepResult EstatePorts::applyUpgrades(const HostConfig& host) {
    // In flight elsewhere (the host lock, or apt's own lock held by another
    // apt run) or our ssh session lost: Pending, so the next attempt waits
    // instead of starting a second apt beside the first.
    const auto waiting = [](const ProcessResult& result, const std::string& what) -> std::optional<StepResult> {
        if (lockBusy(result)) return StepResult::pending(what + ": another run holds the host lock", Json{{"lock_busy", true}});
        const std::string text = result.err + result.out;
        if (result.exitCode == 100 && (text.find("Could not get lock") != std::string::npos
                                       || text.find("Unable to acquire the dpkg frontend lock") != std::string::npos)) {
            return StepResult::pending(what + ": another apt run holds the dpkg lock", Json{{"lock_busy", true}});
        }
        if (result.timedOut || result.exitCode == 255) {
            return StepResult::pending(what + ": no answer from the host; it may still run there", Json{{"in_flight", true}});
        }
        return std::nullopt;
    };
    const ProcessResult update = remote(host, sudo(locked({"/usr/bin/apt-get", "-q", "update"})), config_.upgradeTimeoutMs);
    if (update.exitCode != 0) {
        if (update.spawnFailed) return StepResult::failed("ssh could not be started: " + update.err);
        if (auto pending = waiting(update, "apt-get update")) return *pending;
        return StepResult::failed("apt-get update " + why(update));
    }
    const ProcessResult upgrade = remote(host, sudo(locked({"/usr/bin/env", "DEBIAN_FRONTEND=noninteractive", "NEEDRESTART_MODE=l",
                                                            "/usr/bin/apt-get", "-q", "-y",
                                                            "-o", "Dpkg::Options::=--force-confdef",
                                                            "-o", "Dpkg::Options::=--force-confold", "upgrade"})),
                                         config_.upgradeTimeoutMs);
    if (upgrade.exitCode != 0) {
        if (upgrade.spawnFailed) return StepResult::failed("ssh could not be started: " + upgrade.err);
        if (auto pending = waiting(upgrade, "apt-get upgrade")) return *pending;
        return StepResult::failed("apt-get upgrade " + why(upgrade));
    }
    const ProcessResult required = remote(host, {"/usr/bin/test", "-e", "/var/run/reboot-required"}, 30000);
    if (required.exitCode != 0 && required.exitCode != 1) {
        return StepResult::failed("/var/run/reboot-required could not be checked: " + why(required));
    }
    return StepResult::ok("upgrades applied", Json{{"reboot_required", required.exitCode == 0},
                                                   {"apt_output_tail", boundedText(upgrade.out, 2000)}});
}

StepResult EstatePorts::pendingRestartReport(const HostConfig& host) {
    // What the quiet-restart timer could not do on its own: a pending reboot
    // (/var/run/reboot-required) and protected units still stale, which it
    // defers while they are busy or their failover is unavailable.
    const ProcessResult required = remote(host, {"/usr/bin/test", "-e", "/var/run/reboot-required"}, 30000);
    if (required.spawnFailed || required.timedOut || (required.exitCode != 0 && required.exitCode != 1)) {
        return StepResult::failed("/var/run/reboot-required could not be checked: " + why(required));
    }
    Json deferred = Json::array();
    Json checked = Json::array();
    for (const auto& unit : host.units) {
        const ProcessResult stale = remote(host, sudo({config_.serviceHookPath, unit, "stale"}), 60000);
        // Hook exit codes: 0 stale, 15 current, 3 not configured or loaded.
        if (stale.exitCode == 0) deferred.push_back(unit);
        else if (stale.exitCode != 15 && stale.exitCode != 3) return StepResult::failed("swarmhpc-service-hook " + unit + " stale " + why(stale));
        checked.push_back(unit);
    }
    return StepResult::ok("quiet-restart report read", Json{{"reboot_required", required.exitCode == 0},
                                                            {"deferred_units", deferred},
                                                            {"checked_units", checked}});
}

std::string EstatePorts::inventoryPresence(const std::string& hostId) {
    if (!callbacks_.inventoryPresence) return "unavailable";
    return callbacks_.inventoryPresence(hostId);
}

std::optional<bool> EstatePorts::hostHealthy(const HostConfig& host) {
    if (!callbacks_.traceyAgentHealthy) return std::nullopt;
    return callbacks_.traceyAgentHealthy(config_.traceyAgentPrefix + host.id);
}

Json EstatePorts::describePlan(const HostConfig& host, ActionType action, const std::vector<std::string>& units) {
    const auto shell = [](const std::vector<std::string>& argv) {
        std::string text;
        for (const auto& token : argv) text += (text.empty() ? "" : " ") + remoteQuote(token);
        return text;
    };
    const auto onHost = [&](const std::vector<std::string>& command) {
        return shell(sshArgv(host.address, host.sshPort, command));
    };
    const auto wrapperCommand = [&](const WrapperVerb& verb) {
        std::vector<std::string> command{config_.hostWrapperPath};
        command.insert(command.end(), verb.args.begin(), verb.args.end());
        return onHost(sudo(command));
    };
    const auto slurmCommand = [&](const std::vector<std::string>& args) {
        std::vector<std::string> command{config_.scontrolPath};
        command.insert(command.end(), args.begin(), args.end());
        command = sudo(command);
        return config_.slurmVia == "local" ? shell(command)
                                           : shell(sshArgv(config_.slurmControllerAddress, config_.slurmControllerPort, command));
    };
    Json cordon = Json::array();
    Json drain = Json::array();
    Json release = Json::array();
    if (!host.slurmNode.empty()) {
        cordon.push_back(slurmCommand({"update", "NodeName=" + host.slurmNode, "State=DRAIN", "Reason=<slurm.reason_prefix>:nmc:<maintenance_id>"})
                         + "  # skipped if someone else already drained it");
        release.push_back(slurmCommand({"update", "NodeName=" + host.slurmNode, "State=RESUME"})
                          + "  # only if still drained with this operation's reason (the wrapper's undrain usually resumed it)");
    }
    if (!host.k8sNode.empty()) {
        cordon.push_back(shell(kubectl({"get", "node", host.k8sNode, "-o", "jsonpath={.spec.unschedulable}"}))
                         + "  # already unschedulable: left as it is");
        cordon.push_back(shell(kubectl({"cordon", host.k8sNode})));
        std::vector<std::string> args{"drain", host.k8sNode, "--ignore-daemonsets", "--timeout=" + std::to_string(config_.k8sDrainTimeoutSeconds) + "s"};
        if (config_.k8sDeleteEmptyDirData) args.push_back("--delete-emptydir-data");
        drain.push_back(shell(kubectl(args)));
        release.push_back(shell(kubectl({"uncordon", host.k8sNode})) + "  # only if it was schedulable before");
    }
    drain.insert(drain.begin(), wrapperCommand(config_.wrapperDrain)
                                    + "  # re-run until it exits 0; exit 12 (refused) stops for an operator, whose resume --force adds --force");
    release.insert(release.begin(), wrapperCommand(config_.wrapperUndrain) + "  # starts units in reverse order and waits for health");
    Json actionCommands = Json::array();
    switch (action) {
        case ActionType::RestartUnits: {
            std::vector<std::string> command{"/usr/bin/systemctl", "try-restart", "--"};
            command.insert(command.end(), units.begin(), units.end());
            actionCommands.push_back(onHost(sudo(locked(command))) + "  # exit 75: the host lock is busy; wait");
            break;
        }
        case ActionType::Upgrade:
            actionCommands.push_back(onHost(sudo(locked({"/usr/bin/apt-get", "-q", "update"}))));
            actionCommands.push_back(onHost(sudo(locked({"/usr/bin/env", "DEBIAN_FRONTEND=noninteractive", "NEEDRESTART_MODE=l", "/usr/bin/apt-get", "-q", "-y",
                                                         "-o", "Dpkg::Options::=--force-confdef", "-o", "Dpkg::Options::=--force-confold", "upgrade"}))));
            actionCommands.push_back(onHost({"/usr/bin/test", "-e", "/var/run/reboot-required"}) + "  # reboot below only if present");
            [[fallthrough]];
        case ActionType::Reboot:
            actionCommands.push_back(onHost({"/usr/bin/cat", "/proc/sys/kernel/random/boot_id"}));
            actionCommands.push_back(onHost(sudo(locked({"/usr/bin/systemctl", "reboot"}))));
            break;
        case ActionType::ManualHold:
            actionCommands.push_back("none: the host stays drained until `nmc host maintenance resume`");
            break;
    }
    return Json{{"cordon", cordon},
                {"aarnn", runsAarnnHost(host) ? Json("no orchestrator exclusion API: the wrapper stops the worker; Continuum waits until the orchestrator shows no active layers on this host")
                                              : Json("no AARNN worker on this host")},
                {"drain", drain},
                {"drained_check", wrapperCommand(config_.wrapperDrained)},
                {"action", actionCommands},
                {"health_check", onHost({"/usr/bin/systemctl", "is-system-running"}) + "  # running or degraded"},
                {"units_status", wrapperCommand(config_.wrapperStatus)},
                {"release", release},
                {"never", "BMC/IPMI power actions are never part of planned maintenance"}};
}

void EstatePorts::emitEvent(const Json& event) {
    if (callbacks_.emit) callbacks_.emit(event);
}

} // namespace NMC::Server::HostMaintenance
