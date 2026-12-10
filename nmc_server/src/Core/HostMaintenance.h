// HostMaintenance.h
// Planned host maintenance: drain a host, maintain it, let it rejoin, rebalance.
//
// The engine is a persisted per-host state machine. It never talks to a host,
// a scheduler or a BMC itself: every external effect goes through Ports, so the
// same code runs against the estate (HostMaintenanceAdapters.cpp) and against
// fakes in tests/unit/host_maintenance_test.cpp. It depends only on the C++
// standard library, POSIX file calls and nlohmann::json.
#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace NMC::Server::HostMaintenance {

using Json = nlohmann::json;

/// Lifecycle of one maintenance operation. A host that is not under
/// maintenance has no open record and is "active".
enum class State {
    Active,       ///< in service; also the state of a completed operation
    Cordoned,     ///< schedulers place nothing new on the host
    Draining,     ///< existing work is leaving the host
    Drained,      ///< the host carries no protected work
    Maintenance,  ///< the maintenance action runs (or a manual hold)
    Rejoining,    ///< waiting for health, then undrain and uncordon
    Failed,       ///< stopped; needs an operator (resume or abort)
    Aborted       ///< stopped and rolled back, or released by an operator
};

std::string stateName(State state);
std::optional<State> stateFromName(const std::string& name);

enum class ActionType { RestartUnits, Reboot, Upgrade, ManualHold };

std::string actionName(ActionType action);
std::optional<ActionType> actionFromName(const std::string& name);

/// One host that may be put into maintenance.
struct HostConfig {
    std::string id;                        ///< must equal the device inventory id
    std::string address;                   ///< IP address used to reach the host
    int sshPort{22};
    std::string slurmNode;                 ///< empty: not a Slurm node
    std::string k8sNode;                   ///< empty: not a Kubernetes node
    std::vector<std::string> aarnnNodeIds; ///< AARNN worker node ids on this host
    std::vector<std::string> services;     ///< hosted services (capacity rules)
    std::vector<std::string> units;        ///< units restart_units may name
    std::set<ActionType> allowedActions;
};

/// Refuse maintenance unless at least min_remaining other healthy hosts that
/// are not themselves under maintenance also run the service.
struct CapacityRule {
    std::string service;
    int minRemaining{1};
};

/// Optional, disabled-by-default policy: start maintenance on a host whose
/// quiet-restart timer reports work it could not apply quietly.
struct AutomationPolicy {
    bool enabled{false};
    int64_t intervalMs{3600000};
    std::vector<std::string> hosts;
    int windowStartHourUtc{0};   ///< inclusive
    int windowEndHourUtc{24};    ///< exclusive; start == end means always
    bool allowReboot{true};
    bool allowUnitRestart{true};
};

struct Config {
    bool enabled{false};              ///< NMC_HOST_MAINTENANCE_ENABLED=true
    int maxConcurrentHosts{1};
    int64_t tickMs{10000};
    int64_t drainTimeoutMs{30 * 60 * 1000};
    int64_t actionTimeoutMs{60 * 60 * 1000};
    int64_t rebootTimeoutMs{15 * 60 * 1000};
    int64_t rebootGraceMs{3 * 60 * 1000};
    int64_t healthTimeoutMs{15 * 60 * 1000};
    bool slurmEnabled{true};
    /// Slurm drain reasons start with this prefix. It matches the SwarmHPC
    /// service hook's slurm.drain_reason, so the host wrapper's undrain may
    /// resume a node Continuum drained (and refuses nodes others drained).
    std::string slurmReasonPrefix{"swarmhpc-maintenance"};
    bool kubernetesEnabled{true};
    bool aarnnEnabled{true};
    int aarnnMinWorkersRemaining{1};
    bool aarnnRequireStatus{true};
    std::vector<CapacityRule> capacityRules;
    std::vector<HostConfig> hosts;
    AutomationPolicy automation;
    std::string statePath;
};

/// Parse the engine part of the configuration document. Adapter settings
/// (ssh, kubectl, Slurm transport) are read by the adapters.
bool parseConfig(const Json& document, Config& out, std::string& error);

/// Outcome of one external step.
struct StepResult {
    enum class Outcome {
        Ok,          ///< done / condition holds
        Pending,     ///< accepted or not yet true; check again later
        Failed,      ///< hard failure
        Unsupported, ///< the target system offers no such operation
        Refused      ///< refused by host policy (wrapper exit 12): an operator decides
    };
    Outcome outcome{Outcome::Failed};
    std::string detail;
    Json evidence = Json::object();

    static StepResult ok(std::string detail = {}, Json evidence = Json::object());
    static StepResult pending(std::string detail, Json evidence = Json::object());
    static StepResult failed(std::string detail, Json evidence = Json::object());
    static StepResult unsupported(std::string detail);
    static StepResult refused(std::string detail, Json evidence = Json::object());
    bool isOk() const { return outcome == Outcome::Ok; }
};

std::string outcomeName(StepResult::Outcome outcome);

/// Everything the engine does to the outside world.
class Ports {
public:
    virtual ~Ports() = default;

    // Slurm. Cordon drains the node with a reason; it reports
    // evidence.pre_existing=true when someone else had already drained it, in
    // which case release must leave it alone. State is Ok once no job runs.
    virtual StepResult slurmCordon(const HostConfig& host, const std::string& reason) = 0;
    virtual StepResult slurmDrained(const HostConfig& host) = 0;
    virtual StepResult slurmRelease(const HostConfig& host, const std::string& reason) = 0;

    // Kubernetes. Cordon reports evidence.pre_existing=true for a node that
    // was already unschedulable. Drain evicts (PodDisruptionBudgets apply).
    virtual StepResult k8sCordon(const HostConfig& host) = 0;
    virtual StepResult k8sDrain(const HostConfig& host) = 0;
    virtual StepResult k8sRelease(const HostConfig& host) = 0;

    // AARNN. Exclusion and rebalance have no orchestrator API today and
    // return Unsupported; ownership reads the orchestrator status.
    virtual StepResult aarnnExclude(const HostConfig& host) = 0;
    virtual StepResult aarnnHostOwnership(const HostConfig& host) = 0;
    virtual StepResult aarnnRelease(const HostConfig& host) = 0;
    virtual StepResult aarnnRebalance(const HostConfig& host) = 0;
    /// evidence.remaining: AARNN workers not on any of @p excludedHosts.
    virtual StepResult aarnnWorkersRemaining(const std::vector<const HostConfig*>& excludedHosts) = 0;

    // The host itself, through the SwarmHPC host wrapper over ssh. Drain
    // stops taking work and stops units in a safe order; Pending means "run
    // it again" (busy, failover not available now, drain in progress).
    // Drained is Ok once a repeated drain completes. Undrain starts the units
    // in reverse order and waits for their health. Refused means the host's
    // policy refuses (a unit without failover, a Slurm node someone else
    // drained): only an operator's force overrides that, and force never
    // skips the busy or failover checks. Health is the host itself (booted,
    // systemd up), checked before undrain.
    virtual StepResult hostDrain(const HostConfig& host, const std::string& maintenanceId, bool force) = 0;
    virtual StepResult hostDrained(const HostConfig& host, bool force) = 0;
    virtual StepResult hostUndrain(const HostConfig& host, bool force) = 0;
    virtual StepResult hostHealth(const HostConfig& host) = 0;
    /// evidence.boot_id; Pending when the host does not answer.
    virtual StepResult hostBootId(const HostConfig& host) = 0;
    virtual StepResult restartUnits(const HostConfig& host, const std::vector<std::string>& units) = 0;
    /// `systemctl reboot` through the host. Never a BMC power action.
    virtual StepResult reboot(const HostConfig& host) = 0;
    /// apt upgrade with needrestart in list mode; evidence.reboot_required.
    virtual StepResult applyUpgrades(const HostConfig& host) = 0;
    /// Quiet-restart report: evidence.reboot_required, evidence.deferred_units.
    virtual StepResult pendingRestartReport(const HostConfig& host) = 0;

    /// Independent liveness of another host (its Tracey agent); nullopt when
    /// unknown. Unknown never counts as healthy capacity.
    virtual std::optional<bool> hostHealthy(const HostConfig& host) = 0;

    /// Describe the exact commands a step would run (for dry runs).
    virtual Json describePlan(const HostConfig& host, ActionType action, const std::vector<std::string>& units) = 0;

    /// Observability sink: one structured event per transition.
    virtual void emitEvent(const Json& event) { (void)event; }
};

/// Per-scheduler progress kept in the record so every step is idempotent
/// and a restart resumes where it stopped.
struct Mark {
    /// none | cordoned | pre_existing | skipped | unsupported | released | failed
    std::string status{"none"};
    std::string detail;
};

struct Record {
    std::string maintenanceId;
    std::string hostId;
    std::string requestId;
    std::string reason;
    std::string requestedBy;
    ActionType action{ActionType::Reboot};
    std::vector<std::string> units;
    bool automated{false};

    State state{State::Active};
    std::string phase;          ///< step within the state
    int64_t createdAtMs{0};
    int64_t updatedAtMs{0};
    int64_t stateEnteredAtMs{0};
    int64_t deadlineAtMs{0};
    int64_t closedAtMs{0};      ///< non-zero once the record no longer holds the host
    std::string outcome;        ///< completed | rolled_back | released | ...

    Mark slurm;
    Mark k8s;
    Mark aarnn;
    std::string slurmReason;    ///< the exact drain reason this operation set
    bool hostDrainInvoked{false};
    bool k8sDrained{false};

    std::string bootIdBefore;
    int64_t rebootIssuedAtMs{0};
    int rebootAttempts{0};
    bool rebootRequired{false};
    bool upgradeApplied{false};
    int healthAttempts{0};

    bool abortRequested{false};
    std::string abortReason;

    /// A rollback in progress survives restarts and waits (bounded) for the
    /// host wrapper's undrain to report healthy units.
    bool rollingBack{false};
    std::string rollbackReason;
    int64_t rollbackDeadlineAtMs{0};

    /// An operator's explicit override of the host policy's refusals (the
    /// wrapper's --force), granted on resume after an escalation.
    bool force{false};
    std::string forceReason;

    std::string failureStage;
    std::string failureReason;
    State failedFrom{State::Active};

    Json lastEvidence = Json::object();
    std::deque<Json> events;
    int64_t version{0};

    bool open() const { return closedAtMs == 0; }
    Json toJson() const;
    static std::optional<Record> fromJson(const Json& value);
};

struct Counters {
    int64_t started{0};
    int64_t completed{0};
    int64_t rolledBack{0};
    int64_t aborted{0};
    int64_t failed{0};
    int64_t refusedCapacity{0};
    int64_t refusedBusy{0};
    int64_t watchdogSuppressed{0};
    int64_t automationStarted{0};
    Json toJson() const;
    static Counters fromJson(const Json& value);
};

/// The persisted state machine.
class Engine {
public:
    struct Response {
        int status{200};
        Json body = Json::object();  ///< {"message":..., "data":...}
    };

    Engine(Config config, Ports& ports, std::function<int64_t()> clock = {});
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    /// Load the persisted state (a missing file is an empty estate). On a
    /// corrupt file the engine refuses mutations and holds power actions on
    /// every configured host, because it cannot tell which are under
    /// maintenance.
    bool load(std::string& error);

    Response start(const Json& request, const std::string& requestedBy = "");
    Response abort(const Json& request);
    Response resume(const Json& request);
    Response status(const std::string& hostId) const;
    Json list() const;

    /// Non-empty when a BMC/IPMI power action on @p deviceId must be refused
    /// because the host is under planned maintenance (or the state is
    /// unknown). Counts every suppression.
    std::string powerActionBlocker(const std::string& deviceId);

    /// Advance every open operation by at most one step.
    void tick();

    void startBackground();
    void stop();
    void wake();

    const Config& config() const { return config_; }

private:
    Config config_;
    Ports& ports_;
    std::function<int64_t()> clock_;

    mutable std::mutex mutex_;
    std::map<std::string, Record> records_;     ///< host id -> latest record
    std::deque<Json> history_;                  ///< closed records, newest last
    std::deque<Json> recentEvents_;
    std::set<std::string> busy_;                ///< hosts with a step in flight
    Counters counters_;
    bool stateUnavailable_{false};
    std::string stateError_;
    int64_t nextAutomationMs_{0};
    size_t automationCursor_{0};

    std::thread worker_;
    std::condition_variable wakeCv_;
    std::mutex wakeMutex_;
    bool stopRequested_{false};
    std::atomic<bool> wakeRequested_{false};
    std::mutex tickMutex_;

    int64_t now() const;
    const HostConfig* findHost(const std::string& id) const;
    size_t openCountLocked() const;
    std::vector<std::string> openHostsLocked() const;
    bool persistLocked(std::string& error);
    void event(Record& record, const std::string& type, const std::string& message, Json detail = Json::object());
    void enterState(Record& record, State state, const std::string& phase, int64_t deadlineMs = 0);
    void closeRecord(Record& record, State state, const std::string& outcome);
    void fail(Record& record, const std::string& stage, const std::string& reason);
    Json capacityCheck(const HostConfig& host) const;
    Json recordView(const Record& record) const;

    /// Runs external steps on a copy of the record (no lock held), then
    /// commits. Returns false when nothing changed.
    void advance(Record& record, const HostConfig& host);
    void stepCordon(Record& record, const HostConfig& host);
    void stepDrain(Record& record, const HostConfig& host);
    void stepDraining(Record& record, const HostConfig& host);
    void stepAction(Record& record, const HostConfig& host);
    void stepReboot(Record& record, const HostConfig& host);
    void stepRejoin(Record& record, const HostConfig& host);
    void rollback(Record& record, const HostConfig& host, const std::string& why);
    void escalateDrainRefusal(Record& record, const StepResult& result);
    bool commit(Record& record);
    void publishNewEventsLocked(const Record& before, const Record& after);
    void runAutomation();
};

} // namespace NMC::Server::HostMaintenance
