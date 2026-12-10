// HostMaintenance.cpp
// Persisted per-host maintenance state machine. See HostMaintenance.h and
// docs/HOST_MAINTENANCE.md.
#include "HostMaintenance.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iomanip>
#include <random>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace NMC::Server::HostMaintenance {
namespace {

constexpr size_t kMaxEventsPerRecord = 64;
constexpr size_t kMaxRecentEvents = 256;
constexpr size_t kMaxHistory = 32;
constexpr size_t kMaxStateBytes = 8 * 1024 * 1024;
constexpr size_t kMaxDetailBytes = 512;

bool safeIdentifier(const std::string& value, size_t maxLength = 128) {
    if (value.empty() || value.size() > maxLength) return false;
    if (!std::isalnum(static_cast<unsigned char>(value.front()))) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) != 0 || ch == '.' || ch == '_' || ch == '-' || ch == ':';
    });
}

bool safeUnitName(const std::string& value) {
    if (value.empty() || value.size() > 128) return false;
    if (!std::isalnum(static_cast<unsigned char>(value.front()))) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) != 0 || ch == '.' || ch == '_' || ch == '-' || ch == '@' || ch == ':';
    });
}

bool safeAddress(const std::string& value) {
    if (value.empty() || value.size() > 253 || value.front() == '-') return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) != 0 || ch == '.' || ch == '-' || ch == ':';
    });
}

bool printableText(const std::string& value, size_t minLength, size_t maxLength) {
    if (value.size() < minLength || value.size() > maxLength) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch >= 0x20 && ch != 0x7f;
    });
}

std::string bounded(std::string value, size_t maximum = kMaxDetailBytes) {
    if (value.size() > maximum) {
        value.resize(maximum);
        value += "...";
    }
    for (char& ch : value) {
        if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) ch = ' ';
    }
    return value;
}

std::string stringField(const Json& object, const char* key) {
    if (!object.is_object()) return {};
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

bool readSeconds(const Json& object, const char* key, int64_t minimum, int64_t maximum,
                 int64_t& targetMs, std::string& error) {
    if (!object.is_object() || !object.contains(key)) return true;
    const Json& value = object[key];
    if (!value.is_number_integer() || value.get<int64_t>() < minimum || value.get<int64_t>() > maximum) {
        error = std::string(key) + " must be an integer from " + std::to_string(minimum) + " to " + std::to_string(maximum);
        return false;
    }
    targetMs = value.get<int64_t>() * 1000;
    return true;
}

bool readBool(const Json& object, const char* key, bool& target, std::string& error) {
    if (!object.is_object() || !object.contains(key)) return true;
    if (!object[key].is_boolean()) {
        error = std::string(key) + " must be a boolean";
        return false;
    }
    target = object[key].get<bool>();
    return true;
}

bool readStringArray(const Json& object, const char* key, size_t maxItems,
                     const std::function<bool(const std::string&)>& valid,
                     std::vector<std::string>& target, std::string& error) {
    if (!object.is_object() || !object.contains(key)) return true;
    const Json& value = object[key];
    if (!value.is_array() || value.size() > maxItems) {
        error = std::string(key) + " must be an array of at most " + std::to_string(maxItems) + " entries";
        return false;
    }
    std::set<std::string> seen;
    for (const Json& item : value) {
        if (!item.is_string() || !valid(item.get<std::string>()) || !seen.insert(item.get<std::string>()).second) {
            error = std::string(key) + " must contain unique, safe strings";
            return false;
        }
        target.push_back(item.get<std::string>());
    }
    return true;
}

std::string randomHex(size_t bytes) {
    std::random_device device;
    std::ostringstream out;
    for (size_t i = 0; i < bytes; ++i) {
        out << std::hex << std::setw(2) << std::setfill('0') << (device() & 0xff);
    }
    return out.str();
}

bool contains(const std::vector<std::string>& values, const std::string& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool runsAarnn(const HostConfig& host) {
    return !host.aarnnNodeIds.empty() || contains(host.services, "aarnn-node");
}

std::string slurmReason(const Record& record) {
    return record.slurmReason.empty() ? "swarmhpc-maintenance:nmc:" + record.maintenanceId : record.slurmReason;
}

bool held(const Mark& mark) {
    return mark.status == "cordoned";
}

bool writeFully(int fd, const std::string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t written = ::write(fd, data.data() + offset, data.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        offset += static_cast<size_t>(written);
    }
    return true;
}

} // namespace

std::string stateName(State state) {
    switch (state) {
        case State::Active: return "active";
        case State::Cordoned: return "cordoned";
        case State::Draining: return "draining";
        case State::Drained: return "drained";
        case State::Maintenance: return "maintenance";
        case State::Rejoining: return "rejoining";
        case State::Failed: return "failed";
        case State::Aborted: return "aborted";
    }
    return "unknown";
}

std::optional<State> stateFromName(const std::string& name) {
    for (State state : {State::Active, State::Cordoned, State::Draining, State::Drained,
                        State::Maintenance, State::Rejoining, State::Failed, State::Aborted}) {
        if (stateName(state) == name) return state;
    }
    return std::nullopt;
}

std::string actionName(ActionType action) {
    switch (action) {
        case ActionType::RestartUnits: return "restart_units";
        case ActionType::Reboot: return "reboot";
        case ActionType::Upgrade: return "upgrade";
        case ActionType::ManualHold: return "manual_hold";
    }
    return "unknown";
}

std::optional<ActionType> actionFromName(const std::string& name) {
    for (ActionType action : {ActionType::RestartUnits, ActionType::Reboot, ActionType::Upgrade, ActionType::ManualHold}) {
        if (actionName(action) == name) return action;
    }
    return std::nullopt;
}

std::string outcomeName(StepResult::Outcome outcome) {
    switch (outcome) {
        case StepResult::Outcome::Ok: return "ok";
        case StepResult::Outcome::Pending: return "pending";
        case StepResult::Outcome::Failed: return "failed";
        case StepResult::Outcome::Unsupported: return "unsupported";
        case StepResult::Outcome::Refused: return "refused";
    }
    return "unknown";
}

StepResult StepResult::ok(std::string detail, Json evidence) {
    return {Outcome::Ok, std::move(detail), std::move(evidence)};
}
StepResult StepResult::pending(std::string detail, Json evidence) {
    return {Outcome::Pending, std::move(detail), std::move(evidence)};
}
StepResult StepResult::failed(std::string detail, Json evidence) {
    return {Outcome::Failed, std::move(detail), std::move(evidence)};
}
StepResult StepResult::unsupported(std::string detail) {
    return {Outcome::Unsupported, std::move(detail), Json::object()};
}

StepResult StepResult::refused(std::string detail, Json evidence) {
    return {Outcome::Refused, std::move(detail), std::move(evidence)};
}

bool parseConfig(const Json& document, Config& out, std::string& error) {
    Config config;
    config.enabled = out.enabled;
    config.statePath = out.statePath;
    if (!document.is_object()) {
        error = "host maintenance configuration must be a JSON object";
        return false;
    }
    if (document.contains("max_concurrent_hosts")) {
        const Json& value = document["max_concurrent_hosts"];
        if (!value.is_number_integer() || value.get<int>() < 1 || value.get<int>() > 8) {
            error = "max_concurrent_hosts must be an integer from 1 to 8";
            return false;
        }
        config.maxConcurrentHosts = value.get<int>();
    }
    if (!readSeconds(document, "tick_seconds", 2, 300, config.tickMs, error)) return false;
    const Json timeouts = document.value("timeouts", Json::object());
    if (!timeouts.is_object()) {
        error = "timeouts must be an object";
        return false;
    }
    if (!readSeconds(timeouts, "drain_seconds", 60, 86400, config.drainTimeoutMs, error)
        || !readSeconds(timeouts, "action_seconds", 60, 86400, config.actionTimeoutMs, error)
        || !readSeconds(timeouts, "reboot_seconds", 120, 7200, config.rebootTimeoutMs, error)
        || !readSeconds(timeouts, "reboot_grace_seconds", 30, 1800, config.rebootGraceMs, error)
        || !readSeconds(timeouts, "health_seconds", 60, 86400, config.healthTimeoutMs, error)) {
        return false;
    }
    for (const char* section : {"slurm", "kubernetes", "aarnn"}) {
        if (document.contains(section) && !document[section].is_object()) {
            error = std::string(section) + " must be an object";
            return false;
        }
    }
    if (!readBool(document.value("slurm", Json::object()), "enabled", config.slurmEnabled, error)
        || !readBool(document.value("kubernetes", Json::object()), "enabled", config.kubernetesEnabled, error)
        || !readBool(document.value("aarnn", Json::object()), "enabled", config.aarnnEnabled, error)
        || !readBool(document.value("aarnn", Json::object()), "require_status", config.aarnnRequireStatus, error)) {
        return false;
    }
    const Json slurm = document.value("slurm", Json::object());
    if (slurm.contains("reason_prefix")) {
        const std::string prefix = stringField(slurm, "reason_prefix");
        if (!safeIdentifier(prefix, 48)) {
            error = "slurm.reason_prefix must be a simple identifier of at most 48 characters";
            return false;
        }
        config.slurmReasonPrefix = prefix;
    }
    const Json aarnn = document.value("aarnn", Json::object());
    if (aarnn.contains("min_workers_remaining")) {
        if (!aarnn["min_workers_remaining"].is_number_integer() || aarnn["min_workers_remaining"].get<int>() < 0
            || aarnn["min_workers_remaining"].get<int>() > 64) {
            error = "aarnn.min_workers_remaining must be an integer from 0 to 64";
            return false;
        }
        config.aarnnMinWorkersRemaining = aarnn["min_workers_remaining"].get<int>();
    }
    if (document.contains("capacity_rules")) {
        const Json& rules = document["capacity_rules"];
        if (!rules.is_array() || rules.size() > 64) {
            error = "capacity_rules must be an array of at most 64 rules";
            return false;
        }
        for (const Json& rule : rules) {
            const std::string service = stringField(rule, "service");
            if (!safeUnitName(service) || !rule.contains("min_remaining") || !rule["min_remaining"].is_number_integer()
                || rule["min_remaining"].get<int>() < 0 || rule["min_remaining"].get<int>() > 64) {
                error = "each capacity rule needs a safe service name and min_remaining from 0 to 64";
                return false;
            }
            config.capacityRules.push_back({service, rule["min_remaining"].get<int>()});
        }
    }
    if (document.contains("hosts")) {
        const Json& hosts = document["hosts"];
        if (!hosts.is_array() || hosts.size() > 64) {
            error = "hosts must be an array of at most 64 hosts";
            return false;
        }
        std::set<std::string> ids;
        for (const Json& entry : hosts) {
            HostConfig host;
            host.id = stringField(entry, "id");
            host.address = stringField(entry, "address");
            host.slurmNode = stringField(entry, "slurm_node");
            host.k8sNode = stringField(entry, "k8s_node");
            if (!safeIdentifier(host.id, 63) || !ids.insert(host.id).second || !safeAddress(host.address)
                || (!host.slurmNode.empty() && !safeIdentifier(host.slurmNode, 63))
                || (!host.k8sNode.empty() && !safeIdentifier(host.k8sNode, 253))) {
                error = "each host needs a unique safe id, an address and safe optional slurm_node/k8s_node names";
                return false;
            }
            if (entry.contains("ssh_port")) {
                if (!entry["ssh_port"].is_number_integer() || entry["ssh_port"].get<int>() < 1 || entry["ssh_port"].get<int>() > 65535) {
                    error = "ssh_port must be from 1 to 65535";
                    return false;
                }
                host.sshPort = entry["ssh_port"].get<int>();
            }
            const auto identifier = [](const std::string& v) { return safeIdentifier(v); };
            if (!readStringArray(entry, "aarnn_node_ids", 16, identifier, host.aarnnNodeIds, error)
                || !readStringArray(entry, "services", 64, safeUnitName, host.services, error)
                || !readStringArray(entry, "units", 64, safeUnitName, host.units, error)) {
                error = "host " + host.id + ": " + error;
                return false;
            }
            std::vector<std::string> actions;
            if (entry.contains("allowed_actions")) {
                if (!readStringArray(entry, "allowed_actions", 4,
                                     [](const std::string& v) { return actionFromName(v).has_value(); },
                                     actions, error)) {
                    error = "host " + host.id + ": allowed_actions must name restart_units, reboot, upgrade or manual_hold";
                    return false;
                }
                for (const auto& name : actions) host.allowedActions.insert(*actionFromName(name));
            } else {
                host.allowedActions = {ActionType::RestartUnits, ActionType::Reboot, ActionType::Upgrade, ActionType::ManualHold};
            }
            config.hosts.push_back(std::move(host));
        }
    }
    if (document.contains("automation")) {
        const Json& automation = document["automation"];
        if (!automation.is_object()) {
            error = "automation must be an object";
            return false;
        }
        if (!readBool(automation, "enabled", config.automation.enabled, error)
            || !readSeconds(automation, "interval_seconds", 300, 7 * 86400, config.automation.intervalMs, error)
            || !readBool(automation, "allow_reboot", config.automation.allowReboot, error)
            || !readBool(automation, "allow_unit_restart", config.automation.allowUnitRestart, error)
            || !readStringArray(automation, "hosts", 64, [](const std::string& v) { return safeIdentifier(v, 63); },
                                config.automation.hosts, error)) {
            error = "automation: " + error;
            return false;
        }
        for (const auto& id : config.automation.hosts) {
            if (std::none_of(config.hosts.begin(), config.hosts.end(), [&](const HostConfig& h) { return h.id == id; })) {
                error = "automation host " + id + " is not a configured host";
                return false;
            }
        }
        if (automation.contains("window_utc")) {
            const Json& window = automation["window_utc"];
            if (!window.is_object() || !window.contains("start_hour") || !window.contains("end_hour")
                || !window["start_hour"].is_number_integer() || !window["end_hour"].is_number_integer()
                || window["start_hour"].get<int>() < 0 || window["start_hour"].get<int>() > 23
                || window["end_hour"].get<int>() < 0 || window["end_hour"].get<int>() > 24) {
                error = "automation.window_utc needs start_hour 0-23 and end_hour 0-24";
                return false;
            }
            config.automation.windowStartHourUtc = window["start_hour"].get<int>();
            config.automation.windowEndHourUtc = window["end_hour"].get<int>();
        }
    }
    if (document.contains("state_path")) {
        const std::string path = stringField(document, "state_path");
        if (path.empty() || path.front() != '/' || path.size() > 1024) {
            error = "state_path must be an absolute path";
            return false;
        }
        config.statePath = path;
    }
    out = std::move(config);
    return true;
}

Json Record::toJson() const {
    const auto mark = [](const Mark& m) { return Json{{"status", m.status}, {"detail", m.detail}}; };
    Json eventArray = Json::array();
    for (const auto& item : events) eventArray.push_back(item);
    return Json{
            {"maintenance_id", maintenanceId},
            {"host_id", hostId},
            {"request_id", requestId},
            {"reason", reason},
            {"requested_by", requestedBy},
            {"action", actionName(action)},
            {"units", units},
            {"automated", automated},
            {"state", stateName(state)},
            {"phase", phase},
            {"open", open()},
            {"created_at_ms", createdAtMs},
            {"updated_at_ms", updatedAtMs},
            {"state_entered_at_ms", stateEnteredAtMs},
            {"deadline_at_ms", deadlineAtMs},
            {"closed_at_ms", closedAtMs},
            {"outcome", outcome},
            {"schedulers", {{"slurm", mark(slurm)}, {"kubernetes", mark(k8s)}, {"aarnn", mark(aarnn)}}},
            {"slurm_reason", slurmReason},
            {"host_drain_invoked", hostDrainInvoked},
            {"k8s_drained", k8sDrained},
            {"boot_id_before", bootIdBefore},
            {"reboot_issued_at_ms", rebootIssuedAtMs},
            {"reboot_attempts", rebootAttempts},
            {"reboot_required", rebootRequired},
            {"upgrade_applied", upgradeApplied},
            {"health_attempts", healthAttempts},
            {"abort_requested", abortRequested},
            {"abort_reason", abortReason},
            {"rolling_back", rollingBack},
            {"rollback_reason", rollbackReason},
            {"rollback_deadline_at_ms", rollbackDeadlineAtMs},
            {"force", force},
            {"force_reason", forceReason},
            {"failure_stage", failureStage},
            {"failure_reason", failureReason},
            {"failed_from", stateName(failedFrom)},
            {"last_evidence", lastEvidence},
            {"events", eventArray},
            {"version", version}};
}

std::optional<Record> Record::fromJson(const Json& value) {
    if (!value.is_object()) return std::nullopt;
    try {
        Record record;
        record.maintenanceId = value.at("maintenance_id").get<std::string>();
        record.hostId = value.at("host_id").get<std::string>();
        record.requestId = value.value("request_id", std::string{});
        record.reason = value.value("reason", std::string{});
        record.requestedBy = value.value("requested_by", std::string{});
        const auto action = actionFromName(value.at("action").get<std::string>());
        const auto state = stateFromName(value.at("state").get<std::string>());
        const auto failedFrom = stateFromName(value.value("failed_from", std::string{"active"}));
        if (!action || !state || !failedFrom || !safeIdentifier(record.maintenanceId) || !safeIdentifier(record.hostId, 63)) {
            return std::nullopt;
        }
        record.action = *action;
        record.state = *state;
        record.failedFrom = *failedFrom;
        record.units = value.value("units", std::vector<std::string>{});
        record.automated = value.value("automated", false);
        record.phase = value.value("phase", std::string{});
        record.createdAtMs = value.value("created_at_ms", int64_t{0});
        record.updatedAtMs = value.value("updated_at_ms", int64_t{0});
        record.stateEnteredAtMs = value.value("state_entered_at_ms", int64_t{0});
        record.deadlineAtMs = value.value("deadline_at_ms", int64_t{0});
        record.closedAtMs = value.value("closed_at_ms", int64_t{0});
        record.outcome = value.value("outcome", std::string{});
        const Json schedulers = value.value("schedulers", Json::object());
        const auto readMark = [&](const char* key, Mark& mark) {
            const Json item = schedulers.value(key, Json::object());
            mark.status = item.value("status", std::string{"none"});
            mark.detail = item.value("detail", std::string{});
        };
        readMark("slurm", record.slurm);
        readMark("kubernetes", record.k8s);
        readMark("aarnn", record.aarnn);
        record.slurmReason = value.value("slurm_reason", std::string{});
        record.hostDrainInvoked = value.value("host_drain_invoked", false);
        record.k8sDrained = value.value("k8s_drained", false);
        record.bootIdBefore = value.value("boot_id_before", std::string{});
        record.rebootIssuedAtMs = value.value("reboot_issued_at_ms", int64_t{0});
        record.rebootAttempts = value.value("reboot_attempts", 0);
        record.rebootRequired = value.value("reboot_required", false);
        record.upgradeApplied = value.value("upgrade_applied", false);
        record.healthAttempts = value.value("health_attempts", 0);
        record.abortRequested = value.value("abort_requested", false);
        record.abortReason = value.value("abort_reason", std::string{});
        record.rollingBack = value.value("rolling_back", false);
        record.rollbackReason = value.value("rollback_reason", std::string{});
        record.rollbackDeadlineAtMs = value.value("rollback_deadline_at_ms", int64_t{0});
        record.force = value.value("force", false);
        record.forceReason = value.value("force_reason", std::string{});
        record.failureStage = value.value("failure_stage", std::string{});
        record.failureReason = value.value("failure_reason", std::string{});
        record.lastEvidence = value.value("last_evidence", Json::object());
        record.version = value.value("version", int64_t{0});
        for (const auto& item : value.value("events", Json::array())) {
            record.events.push_back(item);
            if (record.events.size() > kMaxEventsPerRecord) record.events.pop_front();
        }
        return record;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

Json Counters::toJson() const {
    return Json{{"started_total", started},
                {"completed_total", completed},
                {"rolled_back_total", rolledBack},
                {"aborted_total", aborted},
                {"failed_total", failed},
                {"refused_capacity_total", refusedCapacity},
                {"refused_busy_total", refusedBusy},
                {"watchdog_suppressed_total", watchdogSuppressed},
                {"automation_started_total", automationStarted}};
}

Counters Counters::fromJson(const Json& value) {
    Counters counters;
    if (!value.is_object()) return counters;
    counters.started = value.value("started_total", int64_t{0});
    counters.completed = value.value("completed_total", int64_t{0});
    counters.rolledBack = value.value("rolled_back_total", int64_t{0});
    counters.aborted = value.value("aborted_total", int64_t{0});
    counters.failed = value.value("failed_total", int64_t{0});
    counters.refusedCapacity = value.value("refused_capacity_total", int64_t{0});
    counters.refusedBusy = value.value("refused_busy_total", int64_t{0});
    counters.watchdogSuppressed = value.value("watchdog_suppressed_total", int64_t{0});
    counters.automationStarted = value.value("automation_started_total", int64_t{0});
    return counters;
}

// ---------------------------------------------------------------------------
// Engine

Engine::Engine(Config config, Ports& ports, std::function<int64_t()> clock)
    : config_(std::move(config)), ports_(ports), clock_(std::move(clock)) {
    if (!clock_) {
        clock_ = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                    .count();
        };
    }
}

Engine::~Engine() {
    stop();
}

int64_t Engine::now() const {
    return clock_();
}

const HostConfig* Engine::findHost(const std::string& id) const {
    for (const auto& host : config_.hosts) {
        if (host.id == id) return &host;
    }
    return nullptr;
}

size_t Engine::openCountLocked() const {
    return static_cast<size_t>(std::count_if(records_.begin(), records_.end(),
                                             [](const auto& item) { return item.second.open(); }));
}

std::vector<std::string> Engine::openHostsLocked() const {
    std::vector<std::string> hosts;
    for (const auto& [id, record] : records_) {
        if (record.open()) hosts.push_back(id);
    }
    return hosts;
}

bool Engine::load(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    stateUnavailable_ = false;
    stateError_.clear();
    if (config_.statePath.empty()) {
        stateUnavailable_ = true;
        stateError_ = error = "no host maintenance state path is configured";
        return false;
    }
    const int fd = ::open(config_.statePath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return true;
        stateUnavailable_ = true;
        stateError_ = error = "host maintenance state could not be opened: " + std::string(std::strerror(errno));
        return false;
    }
    struct stat info {};
    std::string content;
    bool readable = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_nlink == 1
                    && static_cast<size_t>(info.st_size) <= kMaxStateBytes && (info.st_mode & 0022) == 0;
    if (readable) {
        content.resize(static_cast<size_t>(info.st_size));
        size_t offset = 0;
        while (offset < content.size()) {
            const ssize_t count = ::read(fd, content.data() + offset, content.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                readable = false;
                break;
            }
            offset += static_cast<size_t>(count);
        }
    }
    ::close(fd);
    if (!readable) {
        stateUnavailable_ = true;
        stateError_ = error = "host maintenance state must be a single-link regular file, not group/world writable, of at most 8 MiB";
        return false;
    }
    const Json document = Json::parse(content, nullptr, false);
    if (document.is_discarded() || !document.is_object() || document.value("schema_version", 0) != 1
        || !document.contains("records") || !document["records"].is_array()) {
        stateUnavailable_ = true;
        stateError_ = error = "host maintenance state is not a valid schema_version 1 document";
        return false;
    }
    std::map<std::string, Record> records;
    for (const Json& item : document["records"]) {
        auto record = Record::fromJson(item);
        if (!record || records.count(record->hostId)) {
            stateUnavailable_ = true;
            stateError_ = error = "host maintenance state contains an invalid or duplicate record";
            return false;
        }
        records.emplace(record->hostId, std::move(*record));
    }
    records_ = std::move(records);
    history_.clear();
    for (const Json& item : document.value("history", Json::array())) {
        history_.push_back(item);
        if (history_.size() > kMaxHistory) history_.pop_front();
    }
    counters_ = Counters::fromJson(document.value("counters", Json::object()));
    recentEvents_.clear();
    for (const Json& item : document.value("recent_events", Json::array())) {
        recentEvents_.push_back(item);
        if (recentEvents_.size() > kMaxRecentEvents) recentEvents_.pop_front();
    }
    return true;
}

bool Engine::persistLocked(std::string& error) {
    if (config_.statePath.empty()) {
        error = "no host maintenance state path is configured";
        return false;
    }
    Json records = Json::array();
    for (const auto& [id, record] : records_) {
        (void)id;
        records.push_back(record.toJson());
    }
    Json history = Json::array();
    for (const auto& item : history_) history.push_back(item);
    Json events = Json::array();
    for (const auto& item : recentEvents_) events.push_back(item);
    const Json document{{"schema_version", 1},
                        {"saved_at_ms", now()},
                        {"records", records},
                        {"history", history},
                        {"counters", counters_.toJson()},
                        {"recent_events", events}};
    const std::string payload = document.dump(2) + "\n";
    const std::filesystem::path target(config_.statePath);
    const std::filesystem::path directory = target.parent_path();
    const std::string temp = config_.statePath + ".tmp-" + randomHex(8);
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "host maintenance state could not be written: " + std::string(std::strerror(errno));
        return false;
    }
    const bool written = writeFully(fd, payload) && ::fsync(fd) == 0;
    ::close(fd);
    if (!written || ::rename(temp.c_str(), config_.statePath.c_str()) != 0) {
        error = "host maintenance state could not be committed: " + std::string(std::strerror(errno));
        ::unlink(temp.c_str());
        return false;
    }
    const int dirFd = ::open(directory.empty() ? "." : directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        ::fsync(dirFd);
        ::close(dirFd);
    }
    return true;
}

void Engine::event(Record& record, const std::string& type, const std::string& message, Json detail) {
    Json item{{"ts_ms", now()},
              {"host_id", record.hostId},
              {"maintenance_id", record.maintenanceId},
              {"type", type},
              {"state", stateName(record.state)},
              {"phase", record.phase},
              {"message", bounded(message)}};
    if (!detail.empty()) item["detail"] = std::move(detail);
    record.events.push_back(item);
    while (record.events.size() > kMaxEventsPerRecord) record.events.pop_front();
    ports_.emitEvent(item);
}

void Engine::enterState(Record& record, State state, const std::string& phase, int64_t deadlineMs) {
    const State previous = record.state;
    record.state = state;
    record.phase = phase;
    record.stateEnteredAtMs = now();
    if (deadlineMs >= 0) record.deadlineAtMs = deadlineMs;
    if (previous != state) {
        event(record, "state", stateName(previous) + " -> " + stateName(state), Json{{"from", stateName(previous)}, {"to", stateName(state)}});
    }
}

void Engine::closeRecord(Record& record, State state, const std::string& outcome) {
    record.outcome = outcome;
    enterState(record, state, outcome, 0);
    record.closedAtMs = now();
}

void Engine::fail(Record& record, const std::string& stage, const std::string& reason) {
    record.failedFrom = record.state;
    record.failureStage = stage;
    record.failureReason = bounded(reason);
    enterState(record, State::Failed, stage, 0);
    event(record, "failed", "Maintenance stopped at " + stage + ": " + reason
            + ". Nothing further runs until an operator resumes or aborts it.");
}

namespace {
void countTransition(Counters& counters, const Record& before, const Record& after) {
    if (before.open() && !after.open()) {
        if (after.state == State::Active) counters.completed++;
        else if (after.outcome == "rolled_back") counters.rolledBack++;
        else counters.aborted++;
    }
    if (before.state != State::Failed && after.state == State::Failed) counters.failed++;
}
} // namespace

void Engine::publishNewEventsLocked(const Record& before, const Record& after) {
    for (const auto& item : after.events) {
        const int64_t ts = item.value("ts_ms", int64_t{0});
        const std::string message = item.value("message", std::string{});
        const bool known = std::any_of(before.events.begin(), before.events.end(), [&](const Json& old) {
            return old.value("ts_ms", int64_t{0}) == ts && old.value("message", std::string{}) == message;
        });
        if (!known) {
            recentEvents_.push_back(item);
            while (recentEvents_.size() > kMaxRecentEvents) recentEvents_.pop_front();
        }
    }
}

bool Engine::commit(Record& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(record.hostId);
    if (it == records_.end() || it->second.maintenanceId != record.maintenanceId) return false;
    Record& live = it->second;
    if (live.abortRequested && !record.abortRequested) {
        record.abortRequested = true;
        record.abortReason = live.abortReason;
    }
    record.updatedAtMs = now();
    record.version = live.version + 1;
    countTransition(counters_, live, record);
    publishNewEventsLocked(live, record);
    live = record;
    std::string error;
    if (!persistLocked(error)) {
        stateError_ = error;
        return false;
    }
    stateError_.clear();
    return true;
}

Json Engine::capacityCheck(const HostConfig& host) const {
    std::vector<std::string> openHosts;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        openHosts = openHostsLocked();
    }
    Json result{{"sufficient", true}, {"rules", Json::array()}, {"blockers", Json::array()}};
    for (const auto& rule : config_.capacityRules) {
        if (!contains(host.services, rule.service)) continue;
        Json hosts = Json::array();
        int healthy = 0;
        for (const auto& other : config_.hosts) {
            if (other.id == host.id || !contains(other.services, rule.service)) continue;
            const bool underMaintenance = contains(openHosts, other.id);
            const std::optional<bool> live = underMaintenance ? std::optional<bool>{false} : ports_.hostHealthy(other);
            if (!underMaintenance && live.value_or(false)) healthy++;
            hosts.push_back({{"host_id", other.id},
                             {"under_maintenance", underMaintenance},
                             {"healthy", live.has_value() ? Json(*live) : Json(nullptr)}});
        }
        result["rules"].push_back({{"service", rule.service},
                                   {"min_remaining", rule.minRemaining},
                                   {"healthy_remaining", healthy},
                                   {"hosts", hosts}});
        if (healthy < rule.minRemaining) {
            result["blockers"].push_back("Only " + std::to_string(healthy) + " other healthy host(s) run " + rule.service
                                         + "; at least " + std::to_string(rule.minRemaining) + " must remain.");
        }
    }
    if (config_.aarnnEnabled && runsAarnn(host)) {
        std::vector<const HostConfig*> excluded{&host};
        for (const auto& id : openHosts) {
            if (const HostConfig* other = findHost(id)) excluded.push_back(other);
        }
        const StepResult workers = ports_.aarnnWorkersRemaining(excluded);
        Json aarnn{{"min_workers_remaining", config_.aarnnMinWorkersRemaining},
                   {"outcome", outcomeName(workers.outcome)},
                   {"detail", workers.detail},
                   {"evidence", workers.evidence}};
        if (workers.isOk()) {
            const int remaining = workers.evidence.value("remaining", 0);
            aarnn["workers_remaining"] = remaining;
            if (remaining < config_.aarnnMinWorkersRemaining) {
                result["blockers"].push_back("Only " + std::to_string(remaining) + " AARNN worker(s) would remain on other hosts; at least "
                                             + std::to_string(config_.aarnnMinWorkersRemaining) + " must remain.");
            }
        } else if (config_.aarnnRequireStatus) {
            result["blockers"].push_back("AARNN orchestrator status is unavailable, so the remaining worker capacity is unknown: " + workers.detail);
        }
        result["aarnn"] = aarnn;
    }
    result["sufficient"] = result["blockers"].empty();
    return result;
}

Json Engine::recordView(const Record& record) const {
    Json view = record.toJson();
    view["holds_power_actions"] = record.open();
    return view;
}

namespace {
Engine::Response reply(int status, const std::string& message, Json data = Json::object(), const std::string& code = {}) {
    Json body{{"success", status >= 200 && status < 300}, {"message", message}, {"data", std::move(data)}};
    if (!code.empty()) body["data"]["error"] = code;
    return {status, std::move(body)};
}
} // namespace

Engine::Response Engine::start(const Json& request, const std::string& requestedBy) {
    if (!request.is_object()) return reply(400, "Request body must be a JSON object.", {}, "invalid_request");
    const std::string hostId = stringField(request, "host_id");
    const std::string actionText = stringField(request, "action");
    const std::string reason = stringField(request, "reason");
    const std::string requestId = stringField(request, "request_id");
    bool dryRun = false;
    if (request.contains("dry_run")) {
        if (!request["dry_run"].is_boolean()) return reply(400, "dry_run must be a boolean.", {}, "invalid_request");
        dryRun = request["dry_run"].get<bool>();
    }
    std::vector<std::string> units;
    std::string error;
    if (!readStringArray(request, "units", 64, safeUnitName, units, error)) {
        return reply(400, "units " + error + ".", {}, "invalid_request");
    }
    const auto action = actionFromName(actionText);
    if (!safeIdentifier(hostId, 63) || !action || !printableText(reason, 8, 512)
        || (!dryRun && (requestId.size() < 8 || !safeIdentifier(requestId)))) {
        return reply(400, "host_id, action (restart_units, reboot, upgrade or manual_hold), a reason of 8-512 printable "
                          "characters and a request_id of 8-128 safe characters are required.",
                     {}, "invalid_request");
    }
    const HostConfig* host = findHost(hostId);
    if (!host) return reply(404, "Host " + hostId + " is not configured for maintenance.", {}, "host_not_configured");
    if (!host->allowedActions.count(*action)) {
        return reply(400, "Action " + actionText + " is not allowed on " + hostId + ".", {}, "action_not_allowed");
    }
    if (*action == ActionType::RestartUnits) {
        if (units.empty()) return reply(400, "restart_units needs at least one unit.", {}, "invalid_request");
        for (const auto& unit : units) {
            if (!contains(host->units, unit)) {
                return reply(400, "Unit " + unit + " is not configured for " + hostId + ".", {}, "unit_not_allowed");
            }
        }
    } else if (!units.empty()) {
        return reply(400, "units may only be given for restart_units.", {}, "invalid_request");
    }

    if (!dryRun) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stateUnavailable_) return reply(503, "Host maintenance state is unavailable: " + stateError_, {}, "state_unavailable");
        for (const auto& [id, record] : records_) {
            (void)id;
            if (record.requestId != requestId) continue;
            if (record.hostId != hostId || actionName(record.action) != actionText) {
                return reply(409, "request_id was already used for a different maintenance request.", {}, "request_id_conflict");
            }
            return reply(200, "Maintenance request already accepted.", recordView(record));
        }
        for (const auto& item : history_) {
            if (item.value("request_id", std::string{}) == requestId) {
                return reply(409, "request_id belongs to a finished maintenance operation; use a new request_id.", {}, "request_id_conflict");
            }
        }
    }

    std::vector<std::string> openBefore;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        openBefore = openHostsLocked();
    }
    const Json capacity = capacityCheck(*host);
    const Json plan = ports_.describePlan(*host, *action, units);

    std::lock_guard<std::mutex> lock(mutex_);
    Json blockers = Json::array();
    if (!config_.enabled) blockers.push_back("Host maintenance is disabled (NMC_HOST_MAINTENANCE_ENABLED is not true).");
    if (stateUnavailable_) blockers.push_back("Host maintenance state is unavailable: " + stateError_);
    const auto existing = records_.find(hostId);
    if (existing != records_.end() && existing->second.open()) {
        blockers.push_back("Host " + hostId + " is already under maintenance " + existing->second.maintenanceId + ".");
    }
    const std::vector<std::string> openHosts = openHostsLocked();
    if (openHosts.size() >= static_cast<size_t>(config_.maxConcurrentHosts)) {
        blockers.push_back("Only " + std::to_string(config_.maxConcurrentHosts) + " host(s) may be under maintenance at a time.");
    }
    for (const auto& blocker : capacity["blockers"]) blockers.push_back(blocker);
    Json data{{"host_id", hostId},
              {"action", actionText},
              {"units", units},
              {"capacity", capacity},
              {"plan", plan},
              {"hosts_under_maintenance", openHosts},
              {"blockers", blockers}};
    if (dryRun) {
        data["dry_run"] = true;
        data["would_start"] = blockers.empty();
        return reply(200, blockers.empty() ? "Dry run: maintenance could start." : "Dry run: maintenance would be refused.", data);
    }
    if (!config_.enabled) return reply(423, "Host maintenance is disabled by policy.", data, "host_maintenance_disabled");
    if (stateUnavailable_) return reply(503, "Host maintenance state is unavailable.", data, "state_unavailable");
    if (existing != records_.end() && existing->second.open()) {
        return reply(409, "Host " + hostId + " is already under maintenance.", data, "host_already_in_maintenance");
    }
    if (openHosts.size() >= static_cast<size_t>(config_.maxConcurrentHosts)) {
        counters_.refusedBusy++;
        return reply(409, "Another host is under maintenance; only " + std::to_string(config_.maxConcurrentHosts)
                                  + " may be at a time.", data, "maintenance_slot_busy");
    }
    if (!capacity.value("sufficient", false)) {
        counters_.refusedCapacity++;
        return reply(409, "The estate cannot absorb " + hostId + " right now.", data, "capacity_insufficient");
    }
    if (openHosts != openBefore) {
        return reply(409, "Another maintenance operation started during the capacity check; retry.", data, "capacity_check_stale");
    }

    Record record;
    record.hostId = hostId;
    record.maintenanceId = "hm-" + hostId + "-" + std::to_string(now()) + "-" + randomHex(4);
    record.requestId = requestId;
    record.reason = reason;
    record.requestedBy = bounded(requestedBy, 128);
    record.automated = requestedBy == "automation";
    record.action = *action;
    record.units = units;
    record.slurmReason = config_.slurmReasonPrefix + ":nmc:" + record.maintenanceId;
    record.createdAtMs = record.updatedAtMs = record.stateEnteredAtMs = now();
    record.state = State::Active;
    record.phase = "cordon_pending";
    event(record, "started", "Maintenance accepted: " + actionText + " on " + hostId + " (" + reason + ").",
          Json{{"capacity", capacity}});

    std::optional<Record> previous;
    if (existing != records_.end()) previous = existing->second;
    const Counters previousCounters = counters_;
    const std::deque<Json> previousHistory = history_;
    const std::deque<Json> previousEvents = recentEvents_;
    if (previous) {
        history_.push_back(previous->toJson());
        while (history_.size() > kMaxHistory) history_.pop_front();
    }
    records_[hostId] = record;
    counters_.started++;
    publishNewEventsLocked(Record{}, record);
    if (!persistLocked(error)) {
        if (previous) records_[hostId] = *previous; else records_.erase(hostId);
        counters_ = previousCounters;
        history_ = previousHistory;
        recentEvents_ = previousEvents;
        return reply(503, "Maintenance was not started because its state could not be persisted: " + error, data, "state_unavailable");
    }
    data["maintenance"] = recordView(record);
    wakeRequested_ = true;
    wakeCv_.notify_all();
    return reply(202, "Maintenance accepted for " + hostId + "; it runs in the background.", data);
}

Engine::Response Engine::abort(const Json& request) {
    if (!request.is_object()) return reply(400, "Request body must be a JSON object.", {}, "invalid_request");
    const std::string hostId = stringField(request, "host_id");
    const std::string maintenanceId = stringField(request, "maintenance_id");
    const std::string reason = stringField(request, "reason");
    if (!safeIdentifier(hostId, 63) || !printableText(reason, 8, 512) || (!maintenanceId.empty() && !safeIdentifier(maintenanceId))) {
        return reply(400, "host_id and a reason of 8-512 printable characters are required.", {}, "invalid_request");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stateUnavailable_) return reply(503, "Host maintenance state is unavailable: " + stateError_, {}, "state_unavailable");
    auto it = records_.find(hostId);
    if (it == records_.end() || !it->second.open()) return reply(409, "Host " + hostId + " is not under maintenance.", {}, "not_in_maintenance");
    Record& record = it->second;
    if (!maintenanceId.empty() && maintenanceId != record.maintenanceId) {
        return reply(409, "maintenance_id does not match the open operation on " + hostId + ".", {}, "maintenance_id_mismatch");
    }
    const Record before = record;
    Json data = Json::object();
    std::string message;
    int status = 202;
    if (record.state == State::Failed) {
        // A failed operation is released as it stands: the host and the
        // schedulers keep whatever the record still holds, so an operator can
        // bring the host back deliberately. Nothing is retried in a loop.
        Json stillHeld = Json::array();
        if (record.hostDrainInvoked) stillHeld.push_back("host wrapper drain (run the wrapper's undrain)");
        if (held(record.slurm)) stillHeld.push_back("Slurm node " + (findHost(hostId) ? findHost(hostId)->slurmNode : hostId) + " drained with reason " + slurmReason(record));
        if (held(record.k8s)) stillHeld.push_back("Kubernetes node cordoned");
        if (held(record.aarnn)) stillHeld.push_back("AARNN placement exclusion");
        record.abortRequested = true;
        record.abortReason = reason;
        event(record, "released", "Failed maintenance released by an operator without rollback: " + reason, Json{{"still_held", stillHeld}});
        closeRecord(record, State::Aborted, "released");
        data["still_held"] = stillHeld;
        message = "Failed maintenance released without touching the host; undo anything still held by hand.";
        status = 200;
    } else if (record.abortRequested) {
        return reply(200, "Abort already requested.", recordView(record));
    } else {
        record.abortRequested = true;
        record.abortReason = reason;
        event(record, "abort_requested", "Abort requested: " + reason);
        message = record.state == State::Maintenance || record.state == State::Rejoining
                          ? "Abort recorded; the host rejoins once healthy and the operation ends as aborted."
                          : "Abort recorded; the drain is rolled back in the background.";
    }
    record.updatedAtMs = now();
    record.version++;
    countTransition(counters_, before, record);
    publishNewEventsLocked(before, record);
    std::string error;
    if (!persistLocked(error)) {
        stateError_ = error;
        return reply(503, "The abort is held in memory but could not be persisted: " + error, recordView(record), "state_unavailable");
    }
    data["maintenance"] = recordView(record);
    wakeRequested_ = true;
    wakeCv_.notify_all();
    return reply(status, message, data);
}

Engine::Response Engine::resume(const Json& request) {
    if (!request.is_object()) return reply(400, "Request body must be a JSON object.", {}, "invalid_request");
    const std::string hostId = stringField(request, "host_id");
    const std::string maintenanceId = stringField(request, "maintenance_id");
    const std::string from = stringField(request, "from");
    const std::string reason = stringField(request, "reason");
    bool force = false;
    if (request.contains("force")) {
        if (!request["force"].is_boolean()) return reply(400, "force must be a boolean.", {}, "invalid_request");
        force = request["force"].get<bool>();
    }
    if (!safeIdentifier(hostId, 63) || (!maintenanceId.empty() && !safeIdentifier(maintenanceId))
        || (!from.empty() && from != "rejoin" && from != "action" && from != "rollback")
        || (!reason.empty() && !printableText(reason, 8, 512))) {
        return reply(400, "host_id is required; from may be rejoin, action or rollback; a reason has 8-512 printable characters.",
                     {}, "invalid_request");
    }
    if (force && reason.empty()) {
        return reply(400, "force overrides the host's policy refusals: give a reason (8-512 characters) for the record.",
                     {}, "invalid_request");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stateUnavailable_) return reply(503, "Host maintenance state is unavailable: " + stateError_, {}, "state_unavailable");
    if (!config_.enabled) return reply(423, "Host maintenance is disabled by policy.", {}, "host_maintenance_disabled");
    auto it = records_.find(hostId);
    if (it == records_.end() || !it->second.open()) return reply(409, "Host " + hostId + " is not under maintenance.", {}, "not_in_maintenance");
    Record& record = it->second;
    if (!maintenanceId.empty() && maintenanceId != record.maintenanceId) {
        return reply(409, "maintenance_id does not match the open operation on " + hostId + ".", {}, "maintenance_id_mismatch");
    }
    if (busy_.count(hostId)) return reply(409, "A step is running on " + hostId + "; retry shortly.", {}, "step_in_progress");
    const Record before = record;
    if (force && !(record.state == State::Failed
                   && (record.failureStage == "drain_refused" || record.failureStage == "release" || record.failureStage == "rollback"))) {
        return reply(409, "force only applies after the host wrapper refused (failure stages drain_refused, release, rollback).",
                     recordView(record), "force_not_applicable");
    }
    if (force) {
        record.force = true;
        record.forceReason = bounded(reason);
        event(record, "force_granted", "An operator granted --force for the host wrapper (it overrides policy refusals only; "
                                       "busy and failover checks still apply): " + reason);
    }
    if (record.state == State::Maintenance && record.action == ActionType::ManualHold) {
        enterState(record, State::Rejoining, "health_check", now() + config_.healthTimeoutMs);
        event(record, "resumed", "Manual hold ended by an operator; checking health before rejoining.");
    } else if (record.state == State::Failed) {
        const std::string stage = record.failureStage;
        if (stage == "drain_refused" && from == "rollback") {
            record.rollingBack = true;
            record.rollbackReason = "drain refused by the host's policy; an operator chose to roll back";
            record.rollbackDeadlineAtMs = now() + config_.healthTimeoutMs;
            enterState(record, record.failedFrom, "rolling_back", 0);
        } else if (stage == "drain_refused" && force) {
            enterState(record, State::Draining, "verifying", now() + config_.drainTimeoutMs);
        } else if (stage == "drain_refused") {
            return reply(409, "The host's policy refused the drain. Resume with force (and a reason) to override it, "
                              "resume from rollback to bring the host back, or abort to release it as it stands.",
                         recordView(record), "not_resumable");
        } else if (stage == "rollback") {
            record.rollingBack = true;
            record.rollbackDeadlineAtMs = now() + config_.healthTimeoutMs;
            enterState(record, record.failedFrom, "rolling_back", 0);
        } else if ((stage == "action" || stage == "action_timeout" || stage == "reboot_timeout") && from == "action") {
            record.bootIdBefore.clear();
            record.rebootAttempts = 0;
            record.rebootIssuedAtMs = 0;
            enterState(record, State::Maintenance, "action_pending",
                       now() + (record.action == ActionType::Reboot ? config_.rebootTimeoutMs : config_.actionTimeoutMs));
        } else if (stage == "action" || stage == "action_timeout" || stage == "reboot_timeout"
                   || stage == "rejoin_health" || stage == "release") {
            record.healthAttempts = 0;
            enterState(record, State::Rejoining, "health_check", now() + config_.healthTimeoutMs);
        } else {
            return reply(409, "A failure at " + stage + " cannot be resumed; abort it and act by hand.", recordView(record), "not_resumable");
        }
        event(record, "resumed", "Failed maintenance resumed by an operator from " + stage + ".");
        record.failureStage.clear();
        record.failureReason.clear();
    } else {
        return reply(409, "Only a failed operation or a manual hold can be resumed.", recordView(record), "nothing_to_resume");
    }
    record.updatedAtMs = now();
    record.version++;
    countTransition(counters_, before, record);
    publishNewEventsLocked(before, record);
    std::string error;
    if (!persistLocked(error)) {
        record = before;
        return reply(503, "Resume was not applied because its state could not be persisted: " + error, {}, "state_unavailable");
    }
    wakeRequested_ = true;
    wakeCv_.notify_all();
    return reply(202, "Maintenance resumed on " + hostId + ".", Json{{"maintenance", recordView(record)}});
}

Engine::Response Engine::status(const std::string& hostId) const {
    const HostConfig* host = findHost(hostId);
    if (!host) return reply(404, "Host " + hostId + " is not configured for maintenance.", {}, "host_not_configured");
    std::lock_guard<std::mutex> lock(mutex_);
    Json history = Json::array();
    for (const auto& item : history_) {
        if (item.value("host_id", std::string{}) == hostId) history.push_back(item);
    }
    const auto it = records_.find(hostId);
    Json data{{"host_id", hostId},
              {"state_available", !stateUnavailable_},
              {"under_maintenance", stateUnavailable_ || (it != records_.end() && it->second.open())},
              {"state", it != records_.end() && it->second.open() ? stateName(it->second.state) : std::string("active")},
              {"maintenance", it != records_.end() ? recordView(it->second) : Json(nullptr)},
              {"history", history},
              {"host", {{"address", host->address},
                        {"slurm_node", host->slurmNode},
                        {"k8s_node", host->k8sNode},
                        {"aarnn_node_ids", host->aarnnNodeIds},
                        {"services", host->services},
                        {"units", host->units}}}};
    if (stateUnavailable_) data["state_error"] = stateError_;
    return reply(200, "Host maintenance status retrieved.", data);
}

Json Engine::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Json hosts = Json::array();
    Json byState = Json::object();
    for (State state : {State::Active, State::Cordoned, State::Draining, State::Drained,
                        State::Maintenance, State::Rejoining, State::Failed, State::Aborted}) {
        byState[stateName(state)] = 0;
    }
    for (const auto& host : config_.hosts) {
        const auto it = records_.find(host.id);
        const bool open = it != records_.end() && it->second.open();
        const std::string state = open ? stateName(it->second.state) : "active";
        byState[state] = byState[state].get<int>() + 1;
        Json entry{{"host_id", host.id},
                   {"state", state},
                   {"under_maintenance", stateUnavailable_ || open}};
        if (it != records_.end()) {
            entry["maintenance_id"] = it->second.maintenanceId;
            entry["phase"] = it->second.phase;
            entry["action"] = actionName(it->second.action);
            entry["outcome"] = it->second.outcome;
            entry["updated_at_ms"] = it->second.updatedAtMs;
        }
        hosts.push_back(entry);
    }
    Json events = Json::array();
    const size_t first = recentEvents_.size() > 50 ? recentEvents_.size() - 50 : 0;
    for (size_t i = first; i < recentEvents_.size(); ++i) events.push_back(recentEvents_[i]);
    Json metrics = counters_.toJson();
    metrics["open_operations"] = openCountLocked();
    metrics["hosts_by_state"] = byState;
    Json data{{"enabled", config_.enabled},
              {"state_available", !stateUnavailable_},
              {"max_concurrent_hosts", config_.maxConcurrentHosts},
              {"hosts", hosts},
              {"under_maintenance", openHostsLocked()},
              {"metrics", metrics},
              {"recent_events", events},
              {"automation", {{"enabled", config_.automation.enabled},
                              {"hosts", config_.automation.hosts},
                              {"interval_seconds", config_.automation.intervalMs / 1000},
                              {"window_utc", {{"start_hour", config_.automation.windowStartHourUtc},
                                              {"end_hour", config_.automation.windowEndHourUtc}}}}}};
    if (!stateError_.empty()) data["state_error"] = stateError_;
    return data;
}

std::string Engine::powerActionBlocker(const std::string& deviceId) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stateUnavailable_ && findHost(deviceId)) {
        counters_.watchdogSuppressed++;
        return "Host maintenance state is unavailable (" + stateError_ + "); power actions on " + deviceId
               + " are held until it is repaired, because the host may be down on purpose.";
    }
    const auto it = records_.find(deviceId);
    if (it == records_.end() || !it->second.open()) return {};
    counters_.watchdogSuppressed++;
    Record& record = it->second;
    if (record.events.empty() || record.events.back().value("type", std::string{}) != "power_action_suppressed") {
        event(record, "power_action_suppressed", "A BMC power action was refused: the host is under planned maintenance.");
        recentEvents_.push_back(record.events.back());
        while (recentEvents_.size() > kMaxRecentEvents) recentEvents_.pop_front();
    }
    return "Host " + deviceId + " is under planned maintenance " + record.maintenanceId + " (state "
           + stateName(record.state) + "); BMC power actions are held until it completes or an operator aborts it.";
}

// ---------------------------------------------------------------------------
// Stepping

void Engine::tick() {
    std::lock_guard<std::mutex> tickLock(tickMutex_);
    runAutomation();
    std::vector<std::string> hosts;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stateUnavailable_) return;
        if (!stateError_.empty()) {
            // A previous commit could not be persisted: write it now, and take
            // no further external step until the disk accepts it.
            std::string error;
            if (!persistLocked(error)) {
                stateError_ = error;
                return;
            }
            stateError_.clear();
        }
        for (const auto& [id, record] : records_) {
            if (record.open() && record.state != State::Failed) hosts.push_back(id);
        }
    }
    for (const auto& id : hosts) {
        Record record;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = records_.find(id);
            if (it == records_.end() || !it->second.open() || it->second.state == State::Failed) continue;
            record = it->second;
            busy_.insert(id);
        }
        const HostConfig* host = findHost(id);
        if (!host) {
            fail(record, "config", "host " + id + " is no longer in the maintenance configuration");
            commit(record);
        } else {
            advance(record, *host);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        busy_.erase(id);
    }
}

void Engine::advance(Record& record, const HostConfig& host) {
    if (record.rollingBack) {
        rollback(record, host, record.rollbackReason);
        return;
    }
    switch (record.state) {
        case State::Active:
            stepCordon(record, host);
            break;
        case State::Cordoned:
            stepDrain(record, host);
            break;
        case State::Draining:
            stepDraining(record, host);
            break;
        case State::Drained:
            if (record.abortRequested) {
                rollback(record, host, "aborted by an operator: " + record.abortReason);
                return;
            }
            enterState(record, State::Maintenance, "action_pending",
                       record.action == ActionType::ManualHold ? 0
                       : now() + (record.action == ActionType::Reboot ? config_.rebootTimeoutMs : config_.actionTimeoutMs));
            commit(record);
            break;
        case State::Maintenance:
            stepAction(record, host);
            break;
        case State::Rejoining:
            stepRejoin(record, host);
            break;
        case State::Failed:
        case State::Aborted:
            break;
    }
}

void Engine::stepCordon(Record& record, const HostConfig& host) {
    if (record.abortRequested) {
        rollback(record, host, "aborted by an operator: " + record.abortReason);
        return;
    }
    if (record.slurm.status == "none") {
        if (host.slurmNode.empty() || !config_.slurmEnabled) {
            record.slurm = {"skipped", host.slurmNode.empty() ? "not a Slurm node" : "Slurm integration disabled"};
        } else {
            const StepResult result = ports_.slurmCordon(host, slurmReason(record));
            if (!result.isOk()) {
                record.slurm = {"failed", bounded(result.detail)};
                event(record, "slurm_cordon_failed", "Slurm drain of " + host.slurmNode + " failed: " + result.detail);
                rollback(record, host, "Slurm drain failed: " + result.detail);
                return;
            }
            const bool preExisting = result.evidence.value("pre_existing", false);
            record.slurm = {preExisting ? "pre_existing" : "cordoned", bounded(result.detail)};
            event(record, "slurm_cordoned", preExisting
                    ? "Slurm node " + host.slurmNode + " was already drained by someone else; it will be left drained."
                    : "Slurm node " + host.slurmNode + " drained with reason " + slurmReason(record) + ".");
        }
        if (!commit(record)) return;
    }
    if (record.k8s.status == "none") {
        if (host.k8sNode.empty() || !config_.kubernetesEnabled) {
            record.k8s = {"skipped", host.k8sNode.empty() ? "not a Kubernetes node" : "Kubernetes integration disabled"};
        } else {
            const StepResult result = ports_.k8sCordon(host);
            if (!result.isOk()) {
                record.k8s = {"failed", bounded(result.detail)};
                event(record, "k8s_cordon_failed", "Kubernetes cordon of " + host.k8sNode + " failed: " + result.detail);
                rollback(record, host, "Kubernetes cordon failed: " + result.detail);
                return;
            }
            const bool preExisting = result.evidence.value("pre_existing", false);
            record.k8s = {preExisting ? "pre_existing" : "cordoned", bounded(result.detail)};
            event(record, "k8s_cordoned", preExisting
                    ? "Kubernetes node " + host.k8sNode + " was already unschedulable; it will be left cordoned."
                    : "Kubernetes node " + host.k8sNode + " cordoned.");
        }
        if (!commit(record)) return;
    }
    if (record.aarnn.status == "none") {
        if (!config_.aarnnEnabled || !runsAarnn(host)) {
            record.aarnn = {"skipped", config_.aarnnEnabled ? "no AARNN worker on this host" : "AARNN integration disabled"};
        } else {
            const StepResult result = ports_.aarnnExclude(host);
            if (result.outcome == StepResult::Outcome::Unsupported) {
                record.aarnn = {"unsupported", bounded(result.detail)};
                event(record, "aarnn_exclusion_unsupported",
                      "The AARNN orchestrator has no placement exclusion; the host wrapper stops the worker and the "
                      "orchestrator replaces it when its heartbeat expires.");
            } else if (!result.isOk()) {
                record.aarnn = {"failed", bounded(result.detail)};
                rollback(record, host, "AARNN placement exclusion failed: " + result.detail);
                return;
            } else {
                record.aarnn = {"cordoned", bounded(result.detail)};
                event(record, "aarnn_excluded", "AARNN placement excluded from " + host.id + ".");
            }
        }
        if (!commit(record)) return;
    }
    enterState(record, State::Cordoned, "drain_pending", now() + config_.drainTimeoutMs);
    commit(record);
}

void Engine::stepDrain(Record& record, const HostConfig& host) {
    if (record.abortRequested) {
        rollback(record, host, "aborted by an operator: " + record.abortReason);
        return;
    }
    if (record.deadlineAtMs > 0 && now() > record.deadlineAtMs) {
        rollback(record, host, "drain did not start within the drain timeout");
        return;
    }
    if (!record.hostDrainInvoked) {
        // Write-ahead: once the drain may have run, rollback must undrain.
        record.hostDrainInvoked = true;
        record.phase = "host_drain";
        if (!commit(record)) return;
        const StepResult result = ports_.hostDrain(host, record.maintenanceId, record.force);
        record.lastEvidence = Json{{"host_drain", {{"outcome", outcomeName(result.outcome)}, {"detail", bounded(result.detail)}, {"evidence", result.evidence}}}};
        if (result.outcome == StepResult::Outcome::Refused) {
            escalateDrainRefusal(record, result);
            return;
        }
        if (result.outcome == StepResult::Outcome::Failed || result.outcome == StepResult::Outcome::Unsupported) {
            event(record, "host_drain_failed", "Host wrapper drain failed: " + result.detail);
            rollback(record, host, "host wrapper drain failed: " + result.detail);
            return;
        }
        event(record, "host_drain_started", "Host wrapper drain " + outcomeName(result.outcome) + ": " + result.detail);
        if (!commit(record)) return;
    }
    if ((held(record.k8s) || record.k8s.status == "pre_existing") && !record.k8sDrained) {
        record.phase = "k8s_drain";
        const StepResult result = ports_.k8sDrain(host);
        if (result.outcome == StepResult::Outcome::Failed) {
            event(record, "k8s_drain_failed", "Kubernetes drain failed: " + result.detail);
            rollback(record, host, "Kubernetes drain failed: " + result.detail);
            return;
        }
        if (result.isOk()) {
            record.k8sDrained = true;
            event(record, "k8s_drained", "Kubernetes node " + host.k8sNode + " drained.");
        }
    }
    enterState(record, State::Draining, "verifying", -1);
    commit(record);
}

void Engine::stepDraining(Record& record, const HostConfig& host) {
    if (record.abortRequested) {
        rollback(record, host, "aborted by an operator: " + record.abortReason);
        return;
    }
    if (record.deadlineAtMs > 0 && now() > record.deadlineAtMs) {
        event(record, "drain_timeout", "The host did not drain within " + std::to_string(config_.drainTimeoutMs / 1000) + " s; rolling back.",
              record.lastEvidence);
        rollback(record, host, "drain timeout after " + std::to_string(config_.drainTimeoutMs / 1000) + " s");
        return;
    }
    Json evidence = Json::object();
    std::vector<std::string> waiting;
    const auto check = [&](const char* name, const StepResult& result) {
        evidence[name] = {{"outcome", outcomeName(result.outcome)}, {"detail", bounded(result.detail)}, {"evidence", result.evidence}};
        if (!result.isOk()) waiting.push_back(name);
        return result.outcome != StepResult::Outcome::Failed;
    };
    bool hardFailure = false;
    std::string failure;
    const StepResult hostResult = ports_.hostDrained(host, record.force);
    if (hostResult.outcome == StepResult::Outcome::Refused) {
        record.lastEvidence = Json{{"host", {{"outcome", "refused"}, {"detail", bounded(hostResult.detail)}, {"evidence", hostResult.evidence}}}};
        escalateDrainRefusal(record, hostResult);
        return;
    }
    if (!check("host", hostResult)) {
        hardFailure = true;
        failure = "host wrapper reports the drain failed: " + hostResult.detail;
    }
    if (!hardFailure && (held(record.slurm) || record.slurm.status == "pre_existing")) {
        const StepResult result = ports_.slurmDrained(host);
        if (!check("slurm", result)) {
            hardFailure = true;
            failure = "Slurm drain failed: " + result.detail;
        }
    }
    if (!hardFailure && (held(record.k8s) || record.k8s.status == "pre_existing") && !record.k8sDrained) {
        const StepResult result = ports_.k8sDrain(host);
        if (result.isOk()) record.k8sDrained = true;
        if (!check("kubernetes", result)) {
            hardFailure = true;
            failure = "Kubernetes drain failed: " + result.detail;
        }
    }
    if (!hardFailure && config_.aarnnEnabled && runsAarnn(host)) {
        const StepResult result = ports_.aarnnHostOwnership(host);
        // An unreadable orchestrator is not proof that the work moved: wait.
        if (result.outcome == StepResult::Outcome::Failed) {
            evidence["aarnn"] = {{"outcome", "pending"}, {"detail", bounded(result.detail)}, {"evidence", result.evidence}};
            waiting.push_back("aarnn");
        } else {
            check("aarnn", result);
        }
    }
    if (hardFailure) {
        record.lastEvidence = evidence;
        rollback(record, host, failure);
        return;
    }
    record.lastEvidence = evidence;
    if (waiting.empty()) {
        enterState(record, State::Drained, "drained", 0);
        event(record, "drained", "The host is drained: no protected unit, Slurm job, Pod or AARNN network remains.", evidence);
        commit(record);
        return;
    }
    std::string phase = "waiting:";
    for (const auto& name : waiting) phase += " " + name;
    if (phase != record.phase) {
        record.phase = phase;
        commit(record);
    }
}

void Engine::stepAction(Record& record, const HostConfig& host) {
    if (record.action == ActionType::ManualHold) {
        if (record.phase != "holding") {
            record.phase = "holding";
            event(record, "manual_hold", "Manual hold: the host is drained and stays out of service until resumed.");
            commit(record);
            return;
        }
        if (record.abortRequested) {
            enterState(record, State::Rejoining, "health_check", now() + config_.healthTimeoutMs);
            event(record, "hold_aborted", "Manual hold aborted; checking health before rejoining.");
            commit(record);
        }
        return;
    }
    if (record.abortRequested && (record.phase == "action_pending" || record.phase == "reboot_pending")) {
        // Nothing has been issued yet (or the upgrade is done and only its
        // reboot is pending): skip the action and bring the host back.
        enterState(record, State::Rejoining, "health_check", now() + config_.healthTimeoutMs);
        event(record, "action_skipped", "Aborted before the action ran; checking health before rejoining.");
        commit(record);
        return;
    }
    if (record.deadlineAtMs > 0 && now() > record.deadlineAtMs) {
        fail(record, record.action == ActionType::Reboot || record.rebootRequired ? "reboot_timeout" : "action_timeout",
             "the maintenance action did not finish before its deadline");
        commit(record);
        return;
    }
    if (record.phase == "reboot_pending" || record.phase == "reboot_issued" || record.phase == "rebooting"
        || record.phase == "reboot_not_taken") {
        stepReboot(record, host);
        return;
    }
    switch (record.action) {
        case ActionType::RestartUnits: {
            record.phase = "restarting_units";
            if (!commit(record)) return;
            const StepResult result = ports_.restartUnits(host, record.units);
            record.lastEvidence = Json{{"restart_units", {{"outcome", outcomeName(result.outcome)}, {"detail", bounded(result.detail)}, {"evidence", result.evidence}}}};
            if (!result.isOk()) {
                fail(record, "action", "unit restart failed: " + result.detail);
            } else {
                event(record, "units_restarted", "Restarted (try-restart) " + std::to_string(record.units.size()) + " unit(s).");
                enterState(record, State::Rejoining, "health_check", now() + config_.healthTimeoutMs);
            }
            commit(record);
            return;
        }
        case ActionType::Upgrade: {
            if (!record.upgradeApplied) {
                record.phase = "upgrading";
                if (!commit(record)) return;
                const StepResult result = ports_.applyUpgrades(host);
                record.lastEvidence = Json{{"upgrade", {{"outcome", outcomeName(result.outcome)}, {"detail", bounded(result.detail)}, {"evidence", result.evidence}}}};
                if (!result.isOk()) {
                    fail(record, "action", "upgrade failed: " + result.detail);
                    commit(record);
                    return;
                }
                record.upgradeApplied = true;
                record.rebootRequired = result.evidence.value("reboot_required", false);
                event(record, "upgraded", record.rebootRequired
                        ? "Upgrades applied; /var/run/reboot-required is present, so the host reboots."
                        : "Upgrades applied; no reboot is required.", result.evidence);
            }
            if (record.rebootRequired) {
                record.phase = "reboot_pending";
                record.deadlineAtMs = now() + config_.rebootTimeoutMs;
            } else {
                enterState(record, State::Rejoining, "health_check", now() + config_.healthTimeoutMs);
            }
            commit(record);
            return;
        }
        case ActionType::Reboot:
            record.phase = "reboot_pending";
            commit(record);
            return;
        case ActionType::ManualHold:
            return;
    }
}

void Engine::stepReboot(Record& record, const HostConfig& host) {
    if (record.phase == "reboot_pending") {
        if (record.bootIdBefore.empty()) {
            const StepResult boot = ports_.hostBootId(host);
            const std::string bootId = boot.evidence.value("boot_id", std::string{});
            if (!boot.isOk() || bootId.empty()) {
                fail(record, "action", "the boot id could not be read before the reboot: " + boot.detail);
                commit(record);
                return;
            }
            record.bootIdBefore = bootId;
        }
        // Write-ahead: a restart of Continuum after this point waits for the
        // new boot instead of rebooting again at once.
        record.phase = "reboot_issued";
        record.rebootIssuedAtMs = now();
        record.rebootAttempts++;
        if (!commit(record)) return;
        const StepResult result = ports_.reboot(host);
        if (result.outcome == StepResult::Outcome::Failed || result.outcome == StepResult::Outcome::Unsupported) {
            fail(record, "action", "systemctl reboot failed: " + result.detail);
            commit(record);
            return;
        }
        event(record, "reboot_issued", "systemctl reboot issued through the host (attempt " + std::to_string(record.rebootAttempts) + ").");
        record.phase = "rebooting";
        commit(record);
        return;
    }
    // reboot_issued (Continuum restarted mid-request) or rebooting.
    const StepResult boot = ports_.hostBootId(host);
    const std::string bootId = boot.evidence.value("boot_id", std::string{});
    if (boot.isOk() && !bootId.empty() && bootId != record.bootIdBefore) {
        event(record, "rebooted", "The host is back with a new boot id.", Json{{"boot_id_before", record.bootIdBefore}, {"boot_id", bootId}});
        enterState(record, State::Rejoining, "health_check", now() + config_.healthTimeoutMs);
        commit(record);
        return;
    }
    if (boot.isOk() && bootId == record.bootIdBefore && now() - record.rebootIssuedAtMs > config_.rebootGraceMs) {
        if (record.rebootAttempts < 2) {
            event(record, "reboot_not_observed", "The host still runs the old boot after the grace period; issuing the reboot once more.");
            record.phase = "reboot_pending";
            commit(record);
        } else if (record.phase != "reboot_not_taken") {
            record.phase = "reboot_not_taken";
            event(record, "reboot_not_observed", "The host did not reboot after two requests; waiting for the deadline.");
            commit(record);
        }
        return;
    }
    if (record.phase == "reboot_issued") {
        record.phase = "rebooting";
        commit(record);
    }
}

void Engine::stepRejoin(Record& record, const HostConfig& host) {
    if (record.phase != "releasing") {
        const StepResult health = ports_.hostHealth(host);
        record.healthAttempts++;
        record.lastEvidence = Json{{"health", {{"outcome", outcomeName(health.outcome)}, {"detail", bounded(health.detail)}, {"evidence", health.evidence}}}};
        if (!health.isOk()) {
            if (record.deadlineAtMs > 0 && now() > record.deadlineAtMs) {
                fail(record, "rejoin_health", "the host or its units did not become healthy: " + health.detail);
                commit(record);
            } else if (record.healthAttempts == 1 || record.healthAttempts % 30 == 0) {
                commit(record);
            }
            return;
        }
        event(record, "healthy", "The host is up; undraining its units.", health.evidence);
        record.phase = "releasing";
        record.healthAttempts = 0;
        record.deadlineAtMs = now() + config_.healthTimeoutMs;
        if (!commit(record)) return;
    }
    if (record.hostDrainInvoked) {
        // The wrapper's undrain starts the units in reverse drain order and
        // waits for each to be healthy. Not healthy yet is retried until the
        // health deadline, then the operation stops (Failed) and stays there.
        const StepResult result = ports_.hostUndrain(host, record.force);
        record.lastEvidence = Json{{"undrain", {{"outcome", outcomeName(result.outcome)}, {"detail", bounded(result.detail)}, {"evidence", result.evidence}}}};
        if (result.outcome == StepResult::Outcome::Refused) {
            fail(record, "release", "the host wrapper refuses to undrain: " + result.detail
                                        + ". Resolve it by hand, or resume with --force as an explicit operator decision.");
            commit(record);
            return;
        }
        if (result.outcome == StepResult::Outcome::Pending) {
            record.healthAttempts++;
            if (record.deadlineAtMs > 0 && now() > record.deadlineAtMs) {
                fail(record, "rejoin_health", "the host's units did not come back healthy: " + result.detail);
                commit(record);
            } else if (record.healthAttempts == 1 || record.healthAttempts % 30 == 0) {
                commit(record);
            }
            return;
        }
        if (!result.isOk()) {
            fail(record, "release", "host wrapper undrain failed: " + result.detail);
            commit(record);
            return;
        }
        record.hostDrainInvoked = false;
        event(record, "host_undrained", "Host wrapper undrained the protected units; they are healthy.", result.evidence);
        if (!commit(record)) return;
    }
    if (held(record.slurm)) {
        const StepResult result = ports_.slurmRelease(host, slurmReason(record));
        if (!result.isOk()) {
            fail(record, "release", "Slurm resume failed: " + result.detail);
            commit(record);
            return;
        }
        record.slurm = {"released", bounded(result.detail)};
        event(record, "slurm_released", "Slurm node " + host.slurmNode + " resumed.");
        if (!commit(record)) return;
    }
    if (held(record.k8s)) {
        const StepResult result = ports_.k8sRelease(host);
        if (!result.isOk()) {
            fail(record, "release", "Kubernetes uncordon failed: " + result.detail);
            commit(record);
            return;
        }
        record.k8s = {"released", bounded(result.detail)};
        event(record, "k8s_released", "Kubernetes node " + host.k8sNode + " uncordoned.");
        if (!commit(record)) return;
    }
    if (held(record.aarnn)) {
        const StepResult result = ports_.aarnnRelease(host);
        if (!result.isOk() && result.outcome != StepResult::Outcome::Unsupported) {
            fail(record, "release", "AARNN placement release failed: " + result.detail);
            commit(record);
            return;
        }
        record.aarnn = {"released", bounded(result.detail)};
        if (!commit(record)) return;
    }
    Json rebalance = Json::object();
    if (config_.aarnnEnabled && runsAarnn(host)) {
        const StepResult result = ports_.aarnnRebalance(host);
        rebalance = {{"aarnn", {{"outcome", outcomeName(result.outcome)}, {"detail", bounded(result.detail)}}}};
        event(record, "rebalance", result.outcome == StepResult::Outcome::Unsupported
                ? "AARNN has no rebalance request; the rejoined worker's Join triggers the orchestrator's own rebalance."
                : "AARNN rebalance " + outcomeName(result.outcome) + ": " + result.detail);
    }
    record.lastEvidence["rebalance"] = rebalance;
    if (record.abortRequested) {
        closeRecord(record, State::Aborted, "aborted_after_maintenance");
        event(record, "aborted", "Maintenance aborted by an operator; the host has rejoined.");
    } else {
        closeRecord(record, State::Active, "completed");
        event(record, "completed", "Maintenance complete; the host has rejoined and schedulers re-admit it.");
    }
    commit(record);
}

void Engine::escalateDrainRefusal(Record& record, const StepResult& result) {
    // The host's policy refuses to drain a unit (no failover, or a policy of
    // never stopping it automatically). That is the owner's call, not a
    // timeout: stop here with everything held, and let an operator either
    // resume with --force (an explicit, recorded decision) or roll back.
    event(record, "drain_refused", "The host wrapper refuses to drain: " + result.detail
                                       + ". Waiting for an operator: resume --force, resume --from rollback, or abort.",
          result.evidence);
    fail(record, "drain_refused", "the host wrapper refuses to drain: " + result.detail);
    commit(record);
}

void Engine::rollback(Record& record, const HostConfig& host, const std::string& why) {
    if (!record.rollingBack) {
        // Write-ahead: a restart of Continuum resumes the rollback, never the
        // operation it is undoing.
        record.rollingBack = true;
        record.rollbackReason = bounded(why);
        record.rollbackDeadlineAtMs = now() + config_.healthTimeoutMs;
        record.phase = "rolling_back";
        event(record, "rollback", "Rolling back: " + why);
        if (!commit(record)) return;
    }
    std::vector<std::string> problems;
    std::vector<std::string> waiting;
    const auto note = [&](const std::string& what, const StepResult& result) {
        if (result.outcome == StepResult::Outcome::Pending) waiting.push_back(what + ": " + result.detail);
        else problems.push_back(what + ": " + result.detail);
    };
    if (record.hostDrainInvoked) {
        const StepResult result = ports_.hostUndrain(host, record.force);
        if (result.isOk()) {
            record.hostDrainInvoked = false;
            event(record, "host_undrained", "Host wrapper undrained the protected units.", result.evidence);
        } else {
            note("host undrain", result);
        }
    }
    if (held(record.k8s)) {
        const StepResult result = ports_.k8sRelease(host);
        if (result.isOk()) record.k8s = {"released", bounded(result.detail)};
        else note("Kubernetes uncordon", result);
    }
    if (held(record.aarnn)) {
        const StepResult result = ports_.aarnnRelease(host);
        if (result.isOk() || result.outcome == StepResult::Outcome::Unsupported) record.aarnn = {"released", bounded(result.detail)};
        else note("AARNN release", result);
    }
    if (held(record.slurm)) {
        const StepResult result = ports_.slurmRelease(host, slurmReason(record));
        if (result.isOk()) record.slurm = {"released", bounded(result.detail)};
        else note("Slurm resume", result);
    }
    const auto join = [](const std::vector<std::string>& items) {
        std::string summary;
        for (const auto& item : items) summary += (summary.empty() ? "" : "; ") + item;
        return summary;
    };
    if (!problems.empty() || (!waiting.empty() && now() > record.rollbackDeadlineAtMs)) {
        std::vector<std::string> all = problems;
        all.insert(all.end(), waiting.begin(), waiting.end());
        record.rollingBack = false;
        fail(record, "rollback", record.rollbackReason + "; rollback incomplete: " + join(all));
        commit(record);
        return;
    }
    if (!waiting.empty()) {
        const std::string phase = "rolling_back: waiting for " + join(waiting);
        if (bounded(phase) != record.phase) {
            record.phase = bounded(phase);
            commit(record);
        }
        return;
    }
    record.rollingBack = false;
    record.failureReason = record.rollbackReason;
    closeRecord(record, State::Aborted, record.abortRequested ? "aborted_rolled_back" : "rolled_back");
    event(record, "rolled_back", "Rolled back; the host is back in service: " + record.rollbackReason);
    commit(record);
}

void Engine::runAutomation() {
    const AutomationPolicy& policy = config_.automation;
    if (!policy.enabled || !config_.enabled || policy.hosts.empty()) return;
    const int64_t current = now();
    if (current < nextAutomationMs_) return;
    nextAutomationMs_ = current + policy.intervalMs;
    const int hour = static_cast<int>((current / 3600000) % 24);
    const bool always = policy.windowStartHourUtc == policy.windowEndHourUtc;
    const bool inWindow = always
            || (policy.windowStartHourUtc < policy.windowEndHourUtc
                ? hour >= policy.windowStartHourUtc && hour < policy.windowEndHourUtc
                : hour >= policy.windowStartHourUtc || hour < policy.windowEndHourUtc);
    if (!inWindow) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stateUnavailable_ || openCountLocked() > 0) return;
    }
    for (size_t i = 0; i < policy.hosts.size(); ++i) {
        const size_t index = (automationCursor_ + i) % policy.hosts.size();
        const HostConfig* host = findHost(policy.hosts[index]);
        if (!host) continue;
        const StepResult report = ports_.pendingRestartReport(*host);
        if (!report.isOk()) continue;
        const bool rebootRequired = report.evidence.value("reboot_required", false);
        std::vector<std::string> deferred;
        for (const auto& unit : report.evidence.value("deferred_units", Json::array())) {
            if (unit.is_string() && contains(host->units, unit.get<std::string>())) deferred.push_back(unit.get<std::string>());
        }
        Json request{{"host_id", host->id}, {"request_id", "auto-" + host->id + "-" + std::to_string(current / 60000)}};
        if (rebootRequired && policy.allowReboot && host->allowedActions.count(ActionType::Reboot)) {
            request["action"] = "reboot";
            request["reason"] = "Automated: the quiet-restart timer reports a reboot it cannot apply quietly.";
        } else if (!deferred.empty() && policy.allowUnitRestart && host->allowedActions.count(ActionType::RestartUnits)) {
            request["action"] = "restart_units";
            request["units"] = deferred;
            request["reason"] = "Automated: the quiet-restart timer deferred restarts of busy protected units.";
        } else {
            continue;
        }
        automationCursor_ = index + 1;
        const Response response = start(request, "automation");
        std::lock_guard<std::mutex> lock(mutex_);
        if (response.status == 202) {
            counters_.automationStarted++;
        } else {
            Json item{{"ts_ms", now()}, {"host_id", host->id}, {"type", "automation_refused"},
                      {"message", bounded("Automated maintenance not started: " + response.body.value("message", std::string{}))}};
            recentEvents_.push_back(item);
            while (recentEvents_.size() > kMaxRecentEvents) recentEvents_.pop_front();
            ports_.emitEvent(item);
        }
        return;
    }
}

void Engine::startBackground() {
    std::lock_guard<std::mutex> lock(wakeMutex_);
    if (worker_.joinable()) return;
    stopRequested_ = false;
    worker_ = std::thread([this] {
        std::unique_lock<std::mutex> wakeLock(wakeMutex_);
        while (!stopRequested_) {
            wakeLock.unlock();
            try {
                tick();
            } catch (const std::exception& exception) {
                Json item{{"ts_ms", now()}, {"type", "tick_error"}, {"message", bounded(exception.what())}};
                ports_.emitEvent(item);
            }
            wakeLock.lock();
            wakeCv_.wait_for(wakeLock, std::chrono::milliseconds(config_.tickMs),
                             [this] { return stopRequested_ || wakeRequested_; });
            wakeRequested_ = false;
        }
    });
}

void Engine::wake() {
    std::lock_guard<std::mutex> lock(wakeMutex_);
    wakeRequested_ = true;
    wakeCv_.notify_all();
}

void Engine::stop() {
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        stopRequested_ = true;
        wakeCv_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
}

} // namespace NMC::Server::HostMaintenance
