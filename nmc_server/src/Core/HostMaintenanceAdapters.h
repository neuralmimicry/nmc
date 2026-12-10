// HostMaintenanceAdapters.h
// Estate implementation of HostMaintenance::Ports.
//
// Every external effect is a fixed argument vector run without a shell:
//   - the host itself through ssh (BatchMode, pinned known_hosts, a dedicated
//     key and `sudo -n` for the SwarmHPC host wrapper, systemctl and apt);
//   - Slurm through scontrol, locally or over ssh on the controller;
//   - Kubernetes through kubectl with Continuum's kubeconfig;
//   - AARNN and Tracey through Continuum's own in-process observations.
// No API caller can supply a command, a path or a host address.
#pragma once

#include "HostMaintenance.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace NMC::Server::HostMaintenance {

struct ProcessResult {
    int exitCode{-1};
    std::string out;
    std::string err;
    bool timedOut{false};
    bool spawnFailed{false};
    bool truncated{false};
};

/// Run @p argv (argv[0] must be an absolute path) with a minimal environment,
/// a hard deadline and bounded output. No shell is involved. The command runs
/// in its own process group, so a timeout kills what it started too; once the
/// command itself has exited, a descendant holding its output open is not
/// waited for long and never turns the result into a timeout. Captured output
/// is valid UTF-8 (invalid bytes become U+FFFD).
ProcessResult runProcess(const std::vector<std::string>& argv,
                         int64_t timeoutMs,
                         const std::vector<std::string>& extraEnv = {},
                         size_t maxOutputBytes = 1024 * 1024);

/// Quote one token for the remote shell ssh hands the command to.
std::string remoteQuote(const std::string& value);

struct WrapperVerb {
    std::vector<std::string> args;  ///< arguments after the wrapper path
};

struct AdapterConfig {
    // ssh to the hosts
    std::string sshPath{"/usr/bin/ssh"};
    std::string sshUser{"nmc-maint"};
    std::string sshIdentityFile;
    std::string sshKnownHostsFile;
    int sshConnectTimeoutSeconds{10};
    bool useSudo{true};
    int64_t remoteTimeoutMs{120000};

    // SwarmHPC host wrapper (drains a host's protected units in order)
    // SwarmHPC role needrestart_protect: swarmhpc-host-maintenance
    // [--dry-run] [--force] <drain|undrain|status>, one JSON object on
    // stdout. Exit 0 done, 10 busy, 11 failover unavailable now, 12 refused,
    // 13 unhealthy, 14 pending, 1 error. Drain is re-run until it returns 0.
    std::string hostWrapperPath{"/usr/local/sbin/swarmhpc-host-maintenance"};
    std::string serviceHookPath{"/usr/local/sbin/swarmhpc-service-hook"};
    WrapperVerb wrapperDrain{{"drain"}};
    WrapperVerb wrapperDrained{{"drain"}};
    WrapperVerb wrapperUndrain{{"undrain"}};
    WrapperVerb wrapperStatus{{"status"}};
    int64_t wrapperTimeoutMs{15 * 60 * 1000};
    /// Exit codes that mean "not yet; run again": busy, failover unavailable
    /// now, drain pending. Retried until the step's deadline.
    std::vector<int> wrapperPendingExitCodes{10, 11, 14};
    /// Exit codes that mean "refused by the host's policy": an operator
    /// escalation, overridden only by an explicit --force. Anything else
    /// non-zero (13 unhealthy, 1 error) is a failure.
    std::vector<int> wrapperRefusedExitCodes{12};
    /// The host-wide lock the SwarmHPC timer, hook and wrapper share. Unit
    /// restarts, apt and the reboot take it too (flock -n), so they never run
    /// beside a quiet restart or a drain, nor twice at once after a lost ssh
    /// session. Busy is reported as Pending.
    std::string flockPath{"/usr/bin/flock"};
    std::string hostLockFile{"/run/lock/swarmhpc-service-hook.lock"};

    // Slurm
    std::string slurmVia{"ssh"};      ///< ssh | local
    std::string slurmControllerAddress;
    int slurmControllerPort{22};
    std::string scontrolPath{"/usr/bin/scontrol"};

    // Kubernetes
    std::string kubectlPath{"/usr/local/bin/kubectl"};
    std::string kubeconfig;
    std::string kubeContext;
    int64_t k8sDrainTimeoutSeconds{600};
    bool k8sDeleteEmptyDirData{false};

    // Maintenance actions
    int64_t upgradeTimeoutMs{60 * 60 * 1000};
    std::string traceyAgentPrefix{"tracey-"};
};

bool parseAdapterConfig(const Json& document, AdapterConfig& out, std::string& error);

class EstatePorts : public Ports {
public:
    struct Callbacks {
        /// Continuum's AARNN inventory payload (nodes, networks, orchestrators).
        std::function<Json(std::string& error)> aarnnInventory;
        /// Health of a Tracey agent id; nullopt when unknown.
        std::function<std::optional<bool>(const std::string& agentId)> traceyAgentHealthy;
        /// Structured event sink (log line and server event store).
        std::function<void(const Json& event)> emit;
        /// DeviceManagement::inventoryPresence.
        std::function<std::string(const std::string& hostId)> inventoryPresence;
    };

    EstatePorts(AdapterConfig config, Callbacks callbacks);

    StepResult slurmCordon(const HostConfig& host, const std::string& reason) override;
    StepResult slurmDrained(const HostConfig& host) override;
    StepResult slurmRelease(const HostConfig& host, const std::string& reason) override;
    StepResult k8sNodeUnschedulable(const HostConfig& host) override;
    StepResult k8sCordon(const HostConfig& host) override;
    StepResult k8sDrain(const HostConfig& host) override;
    StepResult k8sRelease(const HostConfig& host) override;
    StepResult aarnnExclude(const HostConfig& host) override;
    StepResult aarnnHostOwnership(const HostConfig& host) override;
    StepResult aarnnRelease(const HostConfig& host) override;
    StepResult aarnnRebalance(const HostConfig& host) override;
    StepResult aarnnWorkersRemaining(const std::vector<const HostConfig*>& excludedHosts) override;
    StepResult hostDrain(const HostConfig& host, const std::string& maintenanceId, bool force) override;
    StepResult hostDrained(const HostConfig& host, bool force) override;
    StepResult hostUndrain(const HostConfig& host, bool force) override;
    StepResult hostHealth(const HostConfig& host) override;
    StepResult hostBootId(const HostConfig& host) override;
    StepResult restartUnits(const HostConfig& host, const std::vector<std::string>& units) override;
    StepResult reboot(const HostConfig& host) override;
    StepResult applyUpgrades(const HostConfig& host) override;
    StepResult pendingRestartReport(const HostConfig& host) override;
    std::optional<bool> hostHealthy(const HostConfig& host) override;
    std::string inventoryPresence(const std::string& hostId) override;
    Json describePlan(const HostConfig& host, ActionType action, const std::vector<std::string>& units) override;
    void emitEvent(const Json& event) override;

    /// The argument vector that runs @p remote on @p address over ssh.
    std::vector<std::string> sshArgv(const std::string& address, int port, const std::vector<std::string>& remote) const;

private:
    AdapterConfig config_;
    Callbacks callbacks_;

    std::vector<std::string> sudo(std::vector<std::string> command) const;
    /// @p command under the host-wide lock (flock -n -E 75).
    std::vector<std::string> locked(const std::vector<std::string>& command) const;
    ProcessResult remote(const HostConfig& host, const std::vector<std::string>& command, int64_t timeoutMs) const;
    StepResult wrapper(const HostConfig& host, const WrapperVerb& verb, bool force = false) const;
    ProcessResult scontrol(const std::vector<std::string>& args, bool privileged) const;
    StepResult slurmNodeState(const HostConfig& host, std::string& state, std::string& reason) const;
    std::vector<std::string> kubectl(const std::vector<std::string>& args) const;
    bool nodeOnHost(const Json& node, const HostConfig& host) const;
};

} // namespace NMC::Server::HostMaintenance
