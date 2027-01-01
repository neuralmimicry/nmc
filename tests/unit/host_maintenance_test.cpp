// Unit tests for the planned host maintenance state machine
// (nmc_server/src/Core/HostMaintenance.cpp). Every external effect goes
// through FakePorts, so these tests never reach a host, a scheduler or a BMC.
// The clock is simulated; the state file lives in a private temp directory.

#include "../../nmc_server/src/Core/HostMaintenance.h"
#include "../../nmc_server/src/Core/HostMaintenanceAdapters.h"
#include "../../nmc_server/src/Core/StateFileLock.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace NMC::Server::HostMaintenance;

namespace {
int failures = 0;

void check(bool condition, const std::string& name) {
    std::cout << (condition ? "ok   " : "FAIL ") << name << "\n";
    if (!condition) ++failures;
}

struct FakePorts : Ports {
    std::vector<std::string> calls;
    std::vector<StepResult> undrainScript;  // consumed first, then hostUndrainResult
    std::vector<StepResult> restartScript;  // consumed first, then restartResult
    std::vector<StepResult> rebootScript;   // consumed first, then the default reboot behaviour
    bool forced = false;               // any wrapper call carried --force
    std::vector<std::string> forcedCalls;  // wrapper calls that carried --force
    bool refusedUnlessForced = false;  // hostDrained succeeds once --force is given
    bool k8sUnschedulable = false;     // the node's spec.unschedulable
    bool throwAfterCordon = false;     // simulate NMC dying right after kubectl cordon
    int healthThrows = 0;              // hostHealth raises this many times
    std::map<std::string, std::string> inventory;  // default: present

    StepResult slurmCordonResult = StepResult::ok("drained");
    StepResult slurmDrainedResult = StepResult::ok("no jobs");
    StepResult slurmReleaseResult = StepResult::ok("resumed");
    StepResult k8sCordonResult = StepResult::ok("cordoned");
    StepResult k8sDrainResult = StepResult::ok("drained");
    StepResult k8sReleaseResult = StepResult::ok("uncordoned");
    StepResult aarnnExcludeResult = StepResult::unsupported("no exclusion API");
    StepResult ownershipResult = StepResult::ok("no networks");
    StepResult hostDrainResult = StepResult::ok("drain started");
    StepResult hostDrainedResult = StepResult::ok("drained");
    StepResult hostUndrainResult = StepResult::ok("undrained");
    StepResult healthResult = StepResult::ok("healthy");
    StepResult restartResult = StepResult::ok("restarted");
    StepResult upgradeResult = StepResult::ok("upgraded", Json{{"reboot_required", false}});
    StepResult pendingReport = StepResult::ok("nothing pending", Json{{"reboot_required", false}, {"deferred_units", Json::array()}});
    int aarnnRemaining = 3;
    bool aarnnStatusAvailable = true;
    std::map<std::string, std::optional<bool>> healthy;  // default: healthy

    std::string bootId = "11111111-1111-1111-1111-111111111111";
    std::string nextBootId = "22222222-2222-2222-2222-222222222222";
    bool rebootTakes = true;
    int silentBootReads = 0;  // boot-id reads that time out after a reboot
    std::vector<Json> events;

    StepResult record(const std::string& name, const HostConfig& host, const StepResult& result) {
        calls.push_back(name + ":" + host.id);
        return result;
    }
    int count(const std::string& name) const {
        return static_cast<int>(std::count_if(calls.begin(), calls.end(), [&](const std::string& call) {
            return call.compare(0, name.size() + 1, name + ":") == 0;
        }));
    }

    StepResult slurmCordon(const HostConfig& h, const std::string&) override { return record("slurmCordon", h, slurmCordonResult); }
    StepResult slurmDrained(const HostConfig& h) override { return record("slurmDrained", h, slurmDrainedResult); }
    StepResult slurmRelease(const HostConfig& h, const std::string&) override { return record("slurmRelease", h, slurmReleaseResult); }
    StepResult k8sNodeUnschedulable(const HostConfig& h) override {
        return record("k8sRead", h, StepResult::ok(k8sUnschedulable ? "unschedulable" : "schedulable", Json{{"unschedulable", k8sUnschedulable}}));
    }
    StepResult k8sCordon(const HostConfig& h) override {
        if (k8sCordonResult.isOk()) k8sUnschedulable = true;
        const StepResult result = record("k8sCordon", h, k8sCordonResult);
        if (throwAfterCordon) {
            throwAfterCordon = false;
            throw std::runtime_error("simulated crash after kubectl cordon");
        }
        return result;
    }
    StepResult k8sDrain(const HostConfig& h) override { return record("k8sDrain", h, k8sDrainResult); }
    StepResult k8sRelease(const HostConfig& h) override {
        if (k8sReleaseResult.isOk()) k8sUnschedulable = false;
        return record("k8sRelease", h, k8sReleaseResult);
    }
    StepResult aarnnExclude(const HostConfig& h) override { return record("aarnnExclude", h, aarnnExcludeResult); }
    StepResult aarnnHostOwnership(const HostConfig& h) override { return record("aarnnHostOwnership", h, ownershipResult); }
    StepResult aarnnRelease(const HostConfig& h) override { return record("aarnnRelease", h, StepResult::unsupported("no API")); }
    StepResult aarnnRebalance(const HostConfig& h) override { return record("aarnnRebalance", h, StepResult::unsupported("no API")); }
    StepResult aarnnWorkersRemaining(const std::vector<const HostConfig*>&) override {
        calls.push_back("aarnnWorkersRemaining:-");
        if (!aarnnStatusAvailable) return StepResult::failed("orchestrator unreachable");
        return StepResult::ok("counted", Json{{"remaining", aarnnRemaining}});
    }
    StepResult hostDrain(const HostConfig& h, const std::string&, bool force) override {
        forced |= force;
        if (force) forcedCalls.push_back("hostDrain");
        return record("hostDrain", h, hostDrainResult);
    }
    StepResult hostDrained(const HostConfig& h, bool force) override {
        forced |= force;
        if (force) forcedCalls.push_back("hostDrained");
        if (force && refusedUnlessForced) return record("hostDrained", h, StepResult::ok("drained with --force"));
        return record("hostDrained", h, hostDrainedResult);
    }
    StepResult hostUndrain(const HostConfig& h, bool force) override {
        forced |= force;
        if (force) forcedCalls.push_back("hostUndrain");
        if (!undrainScript.empty()) {
            const StepResult next = undrainScript.front();
            undrainScript.erase(undrainScript.begin());
            return record("hostUndrain", h, next);
        }
        return record("hostUndrain", h, hostUndrainResult);
    }
    StepResult hostHealth(const HostConfig& h) override {
        if (healthThrows > 0) {
            --healthThrows;
            calls.push_back("hostHealth:" + h.id);
            throw std::runtime_error("simulated failure inside a step");
        }
        return record("hostHealth", h, healthResult);
    }
    StepResult hostBootId(const HostConfig& h) override {
        calls.push_back("hostBootId:" + h.id);
        if (silentBootReads > 0) {
            --silentBootReads;
            return StepResult::pending("ssh timed out");
        }
        return StepResult::ok("read", Json{{"boot_id", bootId}});
    }
    StepResult restartUnits(const HostConfig& h, const std::vector<std::string>&) override {
        if (!restartScript.empty()) {
            const StepResult next = restartScript.front();
            restartScript.erase(restartScript.begin());
            return record("restartUnits", h, next);
        }
        return record("restartUnits", h, restartResult);
    }
    StepResult reboot(const HostConfig& h) override {
        calls.push_back("reboot:" + h.id);
        if (!rebootScript.empty()) {
            const StepResult next = rebootScript.front();
            rebootScript.erase(rebootScript.begin());
            return next;
        }
        if (rebootTakes) {
            bootId = nextBootId;
            silentBootReads = 2;
        }
        return StepResult::pending("connection closed by the reboot");
    }
    StepResult applyUpgrades(const HostConfig& h) override { return record("applyUpgrades", h, upgradeResult); }
    StepResult pendingRestartReport(const HostConfig& h) override { return record("pendingRestartReport", h, pendingReport); }
    std::optional<bool> hostHealthy(const HostConfig& h) override {
        const auto it = healthy.find(h.id);
        return it == healthy.end() ? std::optional<bool>{true} : it->second;
    }
    std::string inventoryPresence(const std::string& hostId) override {
        const auto it = inventory.find(hostId);
        return it == inventory.end() ? "present" : it->second;
    }
    Json describePlan(const HostConfig& h, ActionType action, const std::vector<std::string>&) override {
        return Json{{"host", h.id}, {"action", actionName(action)}};
    }
    void emitEvent(const Json& event) override { events.push_back(event); }
};

struct Clock {
    int64_t ms = 1765000000000;  // fixed simulated epoch
    std::function<int64_t()> fn() {
        return [this] { return ms; };
    }
};

HostConfig makeHost(const std::string& id, const std::string& address, bool aarnn = true) {
    HostConfig host;
    host.id = id;
    host.address = address;
    host.slurmNode = id;
    host.k8sNode = id;
    if (aarnn) host.aarnnNodeIds = {"native-" + id};
    host.services = {"llama-cpp", "aarnn-node"};
    host.units = {"llama-cpp.service", "aarnn-node.service"};
    host.allowedActions = {ActionType::RestartUnits, ActionType::Reboot, ActionType::Upgrade, ActionType::ManualHold};
    return host;
}

struct Fixture {
    std::filesystem::path dir;
    std::string statePath;
    Config config;
    FakePorts ports;
    Clock clock;
    std::unique_ptr<Engine> engine;

    Fixture() {
        char pattern[] = "/tmp/nmc-host-maintenance-test-XXXXXX";
        const char* made = ::mkdtemp(pattern);
        dir = made ? made : "/tmp/nmc-host-maintenance-test-fallback";
        statePath = (dir / "state.json").string();
        config.enabled = true;
        config.statePath = statePath;
        config.drainTimeoutMs = 10 * 60 * 1000;
        config.rebootTimeoutMs = 15 * 60 * 1000;
        config.rebootGraceMs = 3 * 60 * 1000;
        config.healthTimeoutMs = 5 * 60 * 1000;
        config.actionTimeoutMs = 30 * 60 * 1000;
        config.capacityRules = {{"llama-cpp", 1}};
        config.hosts = {makeHost("qc01", "192.168.1.61"), makeHost("qc02", "192.168.1.62"), makeHost("qc03", "192.168.1.63")};
        restart();
    }
    ~Fixture() {
        engine.reset();
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
    /// Simulate an NMC restart: a new engine over the same state file.
    bool restart() {
        engine.reset();
        engine = std::make_unique<Engine>(config, ports, clock.fn());
        std::string error;
        return engine->load(error);
    }
    Engine::Response start(const std::string& host, const std::string& action, const std::string& requestId,
                           Json extra = Json::object()) {
        Json request{{"host_id", host}, {"action", action}, {"reason", "kernel update on " + host}, {"request_id", requestId}};
        for (auto& [key, value] : extra.items()) request[key] = value;
        return engine->start(request, "test");
    }
    Json record(const std::string& host) {
        return engine->status(host).body["data"]["maintenance"];
    }
    std::string state(const std::string& host) {
        return engine->status(host).body["data"].value("state", std::string{});
    }
    /// Tick until the record for host is closed or failed (bounded).
    int runUntilSettled(const std::string& host, int64_t stepMs = 10000, int maxTicks = 400) {
        for (int i = 0; i < maxTicks; ++i) {
            const Json r = record(host);
            if (!r.is_null() && (r.value("closed_at_ms", int64_t{0}) != 0 || r.value("state", std::string{}) == "failed")) return i;
            engine->tick();
            clock.ms += stepMs;
        }
        return maxTicks;
    }
    void tickUntilState(const std::string& host, const std::string& wanted, int maxTicks = 50) {
        for (int i = 0; i < maxTicks && record(host).value("state", std::string{}) != wanted; ++i) {
            engine->tick();
            clock.ms += 10000;
        }
    }
};

size_t indexOf(const std::vector<std::string>& calls, const std::string& call) {
    const auto it = std::find(calls.begin(), calls.end(), call);
    return it == calls.end() ? calls.size() : static_cast<size_t>(it - calls.begin());
}

void testHappyPathReboot() {
    Fixture f;
    const auto started = f.start("qc01", "reboot", "change-0001");
    check(started.status == 202, "reboot maintenance is accepted (202)");
    check(!f.engine->powerActionBlocker("qc01").empty(), "power actions are held as soon as maintenance is accepted");
    f.runUntilSettled("qc01");
    const Json r = f.record("qc01");
    check(r.value("state", std::string{}) == "active" && r.value("outcome", std::string{}) == "completed",
          "reboot maintenance completes and the host is active again");
    const auto& c = f.ports.calls;
    check(f.ports.count("reboot") == 1, "systemctl reboot is issued exactly once");
    check(indexOf(c, "slurmCordon:qc01") < indexOf(c, "hostDrain:qc01")
              && indexOf(c, "k8sCordon:qc01") < indexOf(c, "hostDrain:qc01"),
          "schedulers are cordoned before the host wrapper drains");
    check(indexOf(c, "hostDrained:qc01") < indexOf(c, "reboot:qc01"), "the host is verified drained before the reboot");
    check(indexOf(c, "reboot:qc01") < indexOf(c, "hostHealth:qc01")
              && indexOf(c, "hostHealth:qc01") < indexOf(c, "hostUndrain:qc01")
              && indexOf(c, "hostUndrain:qc01") < indexOf(c, "slurmRelease:qc01")
              && indexOf(c, "slurmRelease:qc01") < indexOf(c, "k8sRelease:qc01"),
          "rejoin order: health, then undrain, then Slurm resume, then uncordon");
    check(f.ports.count("aarnnRebalance") == 1, "AARNN rebalance is requested on rejoin");
    check(f.ports.count("aarnnRelease") == 0, "an unsupported AARNN exclusion is not released");
    check(r["schedulers"]["slurm"].value("status", std::string{}) == "released" && r["schedulers"]["kubernetes"].value("status", std::string{}) == "released",
          "Slurm and Kubernetes marks end released");
    check(f.engine->powerActionBlocker("qc01").empty(), "power actions are allowed again after completion");
    check(r.value("slurm_reason", std::string{}).rfind("swarmhpc-maintenance:nmc:hm-qc01-", 0) == 0,
          "the Slurm drain reason carries the SwarmHPC prefix the host hook's undrain accepts");
    const Json list = f.engine->list();
    check(list["metrics"].value("started_total", 0) == 1 && list["metrics"].value("completed_total", 0) == 1,
          "metrics count one started and one completed operation");
    bool sawRebooted = false;
    for (const auto& event : f.ports.events) sawRebooted |= event.value("type", std::string{}) == "rebooted";
    check(sawRebooted, "a rebooted event is emitted when the boot id changes");
}

void testDrainTimeoutRollsBack() {
    Fixture f;
    f.ports.hostDrainedResult = StepResult::pending("aarnn-node.service still busy");
    check(f.start("qc01", "reboot", "change-0002").status == 202, "drain-timeout scenario starts");
    f.runUntilSettled("qc01", 60000);
    const Json r = f.record("qc01");
    check(r.value("state", std::string{}) == "aborted" && r.value("outcome", std::string{}) == "rolled_back",
          "a drain that does not finish in time is rolled back");
    check(f.ports.count("hostUndrain") == 1 && f.ports.count("slurmRelease") == 1 && f.ports.count("k8sRelease") == 1,
          "rollback undrains the host and releases Slurm and Kubernetes once each");
    check(f.ports.count("reboot") == 0, "nothing is rebooted after a drain timeout");
    check(f.engine->powerActionBlocker("qc01").empty(), "a rolled-back host is no longer held");
    check(f.engine->list()["metrics"].value("rolled_back_total", 0) == 1, "rolled_back_total counts the rollback");
}

void testHealthFailureStopsWithoutUndrainLoop() {
    Fixture f;
    f.ports.healthResult = StepResult::pending("aarnn-node.service failed to start");
    check(f.start("qc01", "reboot", "change-0003").status == 202, "health-failure scenario starts");
    f.runUntilSettled("qc01", 30000);
    Json r = f.record("qc01");
    check(r.value("state", std::string{}) == "failed" && r.value("failure_stage", std::string{}) == "rejoin_health",
          "a host that does not become healthy fails at rejoin_health");
    const int healthChecks = f.ports.count("hostHealth");
    for (int i = 0; i < 50; ++i) {
        f.engine->tick();
        f.clock.ms += 60000;
    }
    check(f.ports.count("hostUndrain") == 0 && f.ports.count("slurmRelease") == 0 && f.ports.count("k8sRelease") == 0,
          "a failed health check never undrains or releases the host");
    check(f.ports.count("hostHealth") == healthChecks && f.ports.count("reboot") == 1,
          "a failed operation takes no further step on later ticks (no retry loop)");
    check(!f.engine->powerActionBlocker("qc01").empty(), "a failed operation keeps holding power actions");

    // The operator fixes the unit and resumes from the rejoin.
    f.ports.healthResult = StepResult::ok("healthy");
    const auto resumed = f.engine->resume(Json{{"host_id", "qc01"}});
    check(resumed.status == 202, "a failed rejoin can be resumed");
    f.runUntilSettled("qc01");
    r = f.record("qc01");
    check(r.value("outcome", std::string{}) == "completed" && f.ports.count("hostUndrain") == 1,
          "after resume the host rejoins and is undrained once");
}

void testUnhealthyUnitsFailAfterBoundedUndrain() {
    Fixture f;
    f.ports.hostUndrainResult = StepResult::pending("aarnn-node.service unhealthy");
    check(f.start("qc01", "restart_units", "change-0030", Json{{"units", {"aarnn-node.service"}}}).status == 202,
          "unhealthy-units scenario starts");
    f.runUntilSettled("qc01", 30000);
    const Json r = f.record("qc01");
    check(r.value("state", std::string{}) == "failed" && r.value("failure_stage", std::string{}) == "rejoin_health",
          "units that do not come back healthy fail the operation at rejoin_health");
    const int undrains = f.ports.count("hostUndrain");
    check(undrains >= 2 && undrains <= 12, "undrain is retried only until the health deadline");
    for (int i = 0; i < 50; ++i) {
        f.engine->tick();
        f.clock.ms += 60000;
    }
    check(f.ports.count("hostUndrain") == undrains, "no undrain runs after the operation failed");
    check(f.ports.count("slurmRelease") == 0 && f.ports.count("k8sRelease") == 0,
          "schedulers are not released while the host's units are unhealthy");
}

void testRollbackWaitsForUndrain() {
    Fixture f;
    f.ports.hostDrainedResult = StepResult::pending("busy");
    f.ports.undrainScript = {StepResult::pending("starting"), StepResult::pending("starting")};
    f.start("qc01", "reboot", "change-0031");
    f.runUntilSettled("qc01", 60000);
    const Json r = f.record("qc01");
    check(r.value("outcome", std::string{}) == "rolled_back" && f.ports.count("hostUndrain") == 3,
          "a rollback waits for the wrapper's undrain to report healthy units");
    check(f.ports.count("slurmRelease") >= 1 && f.ports.count("k8sRelease") >= 1, "the rollback releases the schedulers");
}

void testRollbackSurvivesRestart() {
    Fixture f;
    f.ports.hostDrainedResult = StepResult::pending("busy");
    f.ports.hostUndrainResult = StepResult::pending("starting");
    f.start("qc01", "reboot", "change-0032");
    for (int i = 0; i < 200 && !f.record("qc01").value("rolling_back", false); ++i) {
        f.engine->tick();
        f.clock.ms += 60000;
    }
    check(f.record("qc01").value("rolling_back", false), "a drain timeout starts a rollback");
    check(f.restart(), "the engine restarts during the rollback");
    f.ports.hostUndrainResult = StepResult::ok("undrained");
    f.runUntilSettled("qc01");
    check(f.record("qc01").value("outcome", std::string{}) == "rolled_back" && f.ports.count("reboot") == 0,
          "the restarted engine finishes the rollback and never resumes the maintenance");
}

void testDrainRefusalEscalates() {
    {
        Fixture f;
        f.ports.hostDrainResult = StepResult::pending("slurmd draining");
        f.ports.hostDrainedResult = StepResult::refused("refused: nm-webots-shared-world.service has no failover");
        f.ports.refusedUnlessForced = true;
        f.start("qc01", "reboot", "change-0040");
        f.runUntilSettled("qc01");
        Json r = f.record("qc01");
        check(r.value("state", std::string{}) == "failed" && r.value("failure_stage", std::string{}) == "drain_refused",
              "a drain the host's policy refuses (exit 12) stops for an operator instead of rolling back");
        check(f.ports.count("hostUndrain") == 0 && f.ports.count("reboot") == 0 && !f.ports.forced,
              "the escalation neither undrains, reboots nor forces anything by itself");
        check(!f.engine->powerActionBlocker("qc01").empty(), "the escalated host stays held");
        const auto plain = f.engine->resume(Json{{"host_id", "qc01"}});
        check(plain.status == 409 && plain.body["data"].value("error", std::string{}) == "not_resumable",
              "a plain resume does not override the refusal");
        check(f.engine->resume(Json{{"host_id", "qc01"}, {"force", true}}).status == 400, "force needs a reason");
        const auto forced = f.engine->resume(Json{{"host_id", "qc01"}, {"force", true}, {"reason", "owner approved the GPU swap"}});
        check(forced.status == 202, "resume with force and a reason is accepted");
        f.runUntilSettled("qc01");
        r = f.record("qc01");
        check(f.ports.forced && r.value("outcome", std::string{}) == "completed",
              "with the operator's force the drain completes and the maintenance finishes");
        check(std::count(f.ports.forcedCalls.begin(), f.ports.forcedCalls.end(), "hostUndrain") == 0
                  && r.value("force_verb", std::string{"?"}).empty() && !r.value("force_reason", std::string{}).empty(),
              "force applied to the refused drain only: it ended when the drain succeeded, and the undrain ran unforced");
    }
    {
        Fixture f;
        f.ports.hostDrainResult = StepResult::refused("refused: slurm-controller has no failover");
        f.start("qc01", "reboot", "change-0041");
        f.runUntilSettled("qc01");
        check(f.record("qc01").value("failure_stage", std::string{}) == "drain_refused", "a refused first drain escalates too");
        check(f.engine->resume(Json{{"host_id", "qc01"}, {"from", "rollback"}}).status == 202, "an operator may choose to roll back");
        f.runUntilSettled("qc01");
        check(f.record("qc01").value("outcome", std::string{}) == "rolled_back" && f.ports.count("hostUndrain") == 1 && !f.ports.forced,
              "the chosen rollback undrains the host without force");
    }
    {
        Fixture f;
        f.ports.hostUndrainResult = StepResult::failed("the host wrapper reports unhealthy (exit 13)");
        f.start("qc01", "restart_units", "change-0042", Json{{"units", {"llama-cpp.service"}}});
        f.runUntilSettled("qc01");
        check(f.record("qc01").value("failure_stage", std::string{}) == "release" && f.ports.count("hostUndrain") == 1,
              "undrain reporting unhealthy units (exit 13) fails at once, without retries");
        check(f.engine->resume(Json{{"host_id", "qc02"}, {"force", true}, {"reason", "wrong host entirely"}}).status == 409,
              "force cannot be granted to a host that is not under maintenance");
    }
}

void testAbortOfFailedOperationReleasesWithoutTouchingHost() {
    Fixture f;
    f.ports.healthResult = StepResult::pending("not healthy");
    f.start("qc01", "reboot", "change-0004");
    f.runUntilSettled("qc01", 30000);
    const auto aborted = f.engine->abort(Json{{"host_id", "qc01"}, {"reason", "operator takes over by hand"}});
    check(aborted.status == 200, "aborting a failed operation releases it (200)");
    const Json stillHeld = aborted.body["data"]["still_held"];
    check(stillHeld.is_array() && stillHeld.size() >= 2, "the release lists what is still drained or cordoned");
    check(f.ports.count("hostUndrain") == 0 && f.ports.count("slurmRelease") == 0,
          "releasing a failed operation does not touch the host or the schedulers");
    check(f.engine->powerActionBlocker("qc01").empty(), "a released operation no longer holds power actions");
}

void testOneHostAtATime() {
    Fixture f;
    check(f.start("qc01", "reboot", "change-0005").status == 202, "first host starts");
    const auto second = f.start("qc02", "reboot", "change-0006");
    check(second.status == 409 && second.body["data"].value("error", std::string{}) == "maintenance_slot_busy",
          "a second host is refused while one is under maintenance");
    check(f.engine->list()["metrics"].value("refused_busy_total", 0) == 1, "refused_busy_total counts the refusal");
    const auto again = f.start("qc01", "reboot", "change-0005");
    check(again.status == 200, "repeating the same request_id is idempotent");
    const auto conflict = f.start("qc01", "upgrade", "change-0005");
    check(conflict.status == 409 && conflict.body["data"].value("error", std::string{}) == "request_id_conflict",
          "reusing a request_id for a different request is refused");
    f.runUntilSettled("qc01");
    check(f.start("qc02", "reboot", "change-0006").status == 202, "the next host may start once the first completes");
}

void testCapacityRefusal() {
    {
        Fixture f;
        f.ports.healthy["qc02"] = false;
        f.ports.healthy["qc03"] = std::nullopt;  // unknown never counts
        const auto refused = f.start("qc01", "reboot", "change-0007");
        check(refused.status == 409 && refused.body["data"].value("error", std::string{}) == "capacity_insufficient",
              "maintenance is refused when no other healthy host runs the service");
        check(f.ports.count("slurmCordon") == 0, "a refused start touches nothing");
        const auto dry = f.engine->start(Json{{"host_id", "qc01"}, {"action", "reboot"}, {"reason", "what would happen"}, {"dry_run", true}});
        check(dry.status == 200 && dry.body["data"].value("would_start", true) == false && !dry.body["data"]["blockers"].empty(),
              "a dry run reports the capacity blocker without starting");
        check(f.engine->list()["metrics"].value("refused_capacity_total", 0) == 1, "refused_capacity_total counts the refusal");
    }
    {
        Fixture f;
        f.ports.aarnnRemaining = 0;
        f.config.aarnnMinWorkersRemaining = 1;
        const auto refused = f.start("qc01", "reboot", "change-0008");
        check(refused.status == 409, "maintenance is refused when no AARNN worker would remain");
    }
    {
        Fixture f;
        f.ports.aarnnStatusAvailable = false;
        const auto refused = f.start("qc01", "reboot", "change-0009");
        check(refused.status == 409, "maintenance is refused when AARNN capacity cannot be read");
    }
    {
        Fixture f;
        f.config.enabled = false;
        f.restart();
        const auto refused = f.start("qc01", "reboot", "change-0010");
        check(refused.status == 423 && refused.body["data"].value("error", std::string{}) == "host_maintenance_disabled",
              "maintenance is refused (423) while the feature is disabled");
    }
}

void testWatchdogSuppressedDuringMaintenance() {
    Fixture f;
    f.ports.hostDrainedResult = StepResult::pending("busy");
    f.start("qc01", "manual_hold", "change-0011");
    for (int i = 0; i < 3; ++i) {
        f.engine->tick();
        f.clock.ms += 10000;
    }
    const std::string blocker = f.engine->powerActionBlocker("qc01");
    check(blocker.find("planned maintenance") != std::string::npos, "a BMC action on a draining host is refused with a reason");
    f.engine->powerActionBlocker("qc01");
    check(f.engine->powerActionBlocker("qc02").empty(), "other hosts are not held");
    const Json list = f.engine->list();
    check(list["metrics"].value("watchdog_suppressed_total", 0) == 2, "every suppressed power action is counted");
    int suppressedEvents = 0;
    for (const auto& event : f.ports.events) suppressedEvents += event.value("type", std::string{}) == "power_action_suppressed";
    check(suppressedEvents == 1, "repeated suppressions emit one event, not one per attempt");
    bool listed = false;
    for (const auto& host : list["hosts"]) {
        if (host.value("host_id", std::string{}) == "qc01") listed = host.value("under_maintenance", false);
    }
    check(listed && list["under_maintenance"].size() == 1, "the list view marks the host under maintenance for the watchdog");
}

void testPersistenceAcrossRestart() {
    Fixture f;
    f.start("qc01", "reboot", "change-0012");
    f.tickUntilState("qc01", "draining");
    check(f.state("qc01") == "draining", "the operation reaches draining before the restart");
    check(f.restart(), "a restarted engine loads the state file");
    check(f.state("qc01") == "draining" && !f.engine->powerActionBlocker("qc01").empty(),
          "the restarted engine still holds the host in its persisted state");
    // Restart again mid-reboot: the write-ahead phase must not reboot twice.
    f.tickUntilState("qc01", "maintenance");
    for (int i = 0; i < 5 && f.ports.count("reboot") == 0; ++i) {
        f.engine->tick();
        f.clock.ms += 10000;
    }
    check(f.ports.count("reboot") == 1, "the reboot was issued before the second restart");
    check(f.restart(), "a second restart (mid-reboot) loads the state file");
    f.runUntilSettled("qc01");
    check(f.record("qc01").value("outcome", std::string{}) == "completed", "the operation completes after two restarts");
    check(f.ports.count("reboot") == 1 && f.ports.count("hostDrain") == 1 && f.ports.count("slurmCordon") == 1,
          "no step is repeated across restarts (one cordon, one drain, one reboot)");
}

void testCorruptStateHoldsEverything() {
    Fixture f;
    {
        std::ofstream out(f.statePath);
        out << "{not json";
    }
    ::chmod(f.statePath.c_str(), 0600);
    check(!f.restart(), "a corrupt state file is reported");
    check(f.start("qc01", "reboot", "change-0013").status == 503, "no maintenance starts on unknown state");
    check(!f.engine->powerActionBlocker("qc02").empty(), "power actions on configured hosts are held on unknown state");
    check(!f.engine->powerActionBlocker("not-configured").empty(),
          "unknown state holds every device, not only configured hosts (the policy may have failed to load too)");
    check(f.engine->list().value("state_available", true) == false, "the list view reports the state as unavailable");
}

void testPreExistingDrainIsLeftAlone() {
    Fixture f;
    f.ports.slurmCordonResult = StepResult::ok("already drained", Json{{"pre_existing", true}});
    f.ports.k8sUnschedulable = true;
    f.start("qc01", "restart_units", "change-0014", Json{{"units", {"llama-cpp.service"}}});
    f.runUntilSettled("qc01");
    check(f.record("qc01").value("outcome", std::string{}) == "completed", "restart_units completes");
    check(f.ports.count("restartUnits") == 1 && f.ports.count("reboot") == 0, "restart_units restarts units and never reboots");
    check(f.ports.count("slurmRelease") == 0 && f.ports.count("k8sRelease") == 0,
          "a node someone else drained or cordoned is left as it was");
}

void testAbortDuringDrainRollsBack() {
    Fixture f;
    f.ports.hostDrainedResult = StepResult::pending("busy");
    f.start("qc01", "upgrade", "change-0015");
    f.tickUntilState("qc01", "draining");
    const auto aborted = f.engine->abort(Json{{"host_id", "qc01"}, {"reason", "postponed by the owner"}});
    check(aborted.status == 202, "abort during the drain is accepted (202)");
    f.runUntilSettled("qc01");
    const Json r = f.record("qc01");
    check(r.value("state", std::string{}) == "aborted" && r.value("outcome", std::string{}) == "aborted_rolled_back",
          "an aborted drain is rolled back");
    check(f.ports.count("applyUpgrades") == 0 && f.ports.count("hostUndrain") == 1, "no upgrade runs; the host is undrained once");
}

void testManualHoldAndUpgradeReboot() {
    {
        Fixture f;
        f.start("qc01", "manual_hold", "change-0016");
        for (int i = 0; i < 40; ++i) {
            f.engine->tick();
            f.clock.ms += 60000;
        }
        check(f.state("qc01") == "maintenance", "a manual hold stays in maintenance until resumed");
        check(f.engine->resume(Json{{"host_id", "qc01"}}).status == 202, "a manual hold is resumed by an operator");
        f.runUntilSettled("qc01");
        check(f.record("qc01").value("outcome", std::string{}) == "completed", "a resumed hold rejoins and completes");
    }
    {
        Fixture f;
        f.ports.upgradeResult = StepResult::ok("upgraded", Json{{"reboot_required", true}});
        f.start("qc01", "upgrade", "change-0017");
        f.runUntilSettled("qc01");
        check(f.ports.count("applyUpgrades") == 1 && f.ports.count("reboot") == 1,
              "an upgrade that leaves /var/run/reboot-required reboots once");
        check(f.record("qc01").value("outcome", std::string{}) == "completed", "upgrade with reboot completes");
    }
    {
        Fixture f;
        f.ports.rebootTakes = false;
        f.start("qc01", "reboot", "change-0018");
        f.runUntilSettled("qc01", 30000);
        const Json r = f.record("qc01");
        check(r.value("failure_stage", std::string{}) == "reboot_timeout" && f.ports.count("reboot") == 2,
              "a reboot that is not taken is retried once, then fails at the deadline");
        check(f.ports.count("hostUndrain") == 0, "a host that did not reboot stays drained for the operator");
    }
}

void testValidationAndPersistFailure() {
    Fixture f;
    check(f.start("qc01", "restart_units", "change-0019", Json{{"units", {"sshd.service"}}}).status == 400,
          "restart_units refuses units outside the host's list");
    check(f.start("qc01", "reboot", "short").status == 400, "a short request_id is refused");
    check(f.start("nope", "reboot", "change-0020").status == 404, "an unconfigured host is refused");
    check(f.start("qc01", "power_cycle", "change-0021").status == 400, "unknown actions (including power actions) are refused");
    Fixture g;
    g.config.statePath = (g.dir / "missing-dir" / "state.json").string();
    g.restart();
    const auto refused = g.start("qc01", "reboot", "change-0022");
    check(refused.status == 503 && g.record("qc01").is_null(), "nothing starts when the state cannot be persisted");
    check(g.ports.count("slurmCordon") == 0, "an unpersisted start touches nothing");
}

void testAutomationIsOptIn() {
    {
        Fixture f;
        f.ports.pendingReport = StepResult::ok("reboot pending", Json{{"reboot_required", true}, {"deferred_units", Json::array()}});
        f.engine->tick();
        check(f.ports.count("pendingRestartReport") == 0 && f.record("qc02").is_null(), "automation is off by default");
    }
    {
        Fixture f;
        f.config.automation.enabled = true;
        f.config.automation.hosts = {"qc02"};
        f.restart();
        f.ports.pendingReport = StepResult::ok("reboot pending", Json{{"reboot_required", true}, {"deferred_units", Json::array()}});
        f.engine->tick();
        const Json r = f.record("qc02");
        check(!r.is_null() && r.value("action", std::string{}) == "reboot" && r.value("automated", false),
              "enabled automation starts a reboot for a host whose quiet-restart timer reports one pending");
        check(f.engine->list()["metrics"].value("automation_started_total", 0) == 1, "automation_started_total counts it");
    }
}

void testConfigParsing() {
    Config config;
    std::string error;
    const Json good{{"max_concurrent_hosts", 1},
                    {"timeouts", {{"drain_seconds", 900}}},
                    {"capacity_rules", {{{"service", "llama-cpp"}, {"min_remaining", 1}}}},
                    {"hosts", {{{"id", "qc01"}, {"address", "192.168.1.61"}, {"slurm_node", "qc01"},
                                {"services", {"llama-cpp"}}, {"units", {"llama-cpp.service"}},
                                {"allowed_actions", {"reboot", "restart_units"}}}}}};
    check(parseConfig(good, config, error) && config.hosts.size() == 1 && config.drainTimeoutMs == 900000
              && config.hosts[0].allowedActions.count(ActionType::Upgrade) == 0,
          "a valid configuration parses");
    Json bad = good;
    bad["hosts"][0]["address"] = "qc01; reboot";
    check(!parseConfig(bad, config, error), "an unsafe host address is rejected");
    bad = good;
    bad["automation"] = {{"enabled", true}, {"hosts", {"qc09"}}};
    check(!parseConfig(bad, config, error), "automation may only name configured hosts");
    bad = good;
    bad["hosts"][0]["units"] = {"llama-cpp.service --now"};
    check(!parseConfig(bad, config, error), "unit names with spaces or options are rejected");

#ifdef NMC_HOST_MAINTENANCE_EXAMPLE
    {
        std::ifstream in(NMC_HOST_MAINTENANCE_EXAMPLE);
        const Json example = Json::parse(in, nullptr, false);
        Config parsed;
        AdapterConfig parsedAdapters;
        std::string exampleError;
        const bool ok = !example.is_discarded() && parseConfig(example, parsed, exampleError)
                        && parseAdapterConfig(example, parsedAdapters, exampleError);
        check(ok && !parsed.automation.enabled && parsed.maxConcurrentHosts == 1
                  && parsedAdapters.wrapperDrain.args == std::vector<std::string>{"drain"},
              "packaging/host-maintenance.example.json parses, one host at a time, automation off" + (ok ? std::string{} : ": " + exampleError));
    }
#endif
    AdapterConfig adapters;
    check(parseAdapterConfig(Json::object(), adapters, error), "adapter defaults parse");
    check(!parseAdapterConfig(Json{{"ssh", {{"user", "root; id"}}}}, adapters, error), "an unsafe ssh user is rejected");
    check(parseAdapterConfig(Json::object(), adapters, error) && adapters.wrapperRefusedExitCodes == std::vector<int>{12}
              && std::find(adapters.wrapperPendingExitCodes.begin(), adapters.wrapperPendingExitCodes.end(), 13) == adapters.wrapperPendingExitCodes.end(),
          "wrapper exit 12 is a refusal and 13 (unhealthy) a failure by default");
    check(!parseAdapterConfig(Json{{"host_wrapper", {{"pending_exit_codes", {12}}}}}, adapters, error),
          "an exit code cannot be both pending and refused");
}

void testProcessRunnerBounds() {
    const ProcessResult ok = runProcess({"/bin/sh", "-c", "printf hello"}, 5000);
    check(ok.exitCode == 0 && ok.out == "hello" && !ok.timedOut, "runProcess captures stdout and the exit code");
    const ProcessResult slow = runProcess({"/bin/sh", "-c", "sleep 5"}, 200);
    check(slow.timedOut, "runProcess kills a command at its deadline");
    const ProcessResult big = runProcess({"/bin/sh", "-c", "head -c 100000 /dev/zero"}, 5000, {}, 1000);
    check(big.truncated && big.out.size() <= 1000, "runProcess bounds captured output");
    const ProcessResult missing = runProcess({"/nonexistent/binary"}, 1000);
    check(missing.exitCode != 0, "a missing binary is a failure, not a success");
    check(remoteQuote("a'b") == "'a'\\''b'", "remote arguments are single-quoted for the remote shell");
}

// --- Regression tests for the review of PR #52 ------------------------------

bool strictDumps(const Json& value) {
    try {
        (void)value.dump();
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Finding 1: a multibyte character split by truncation, or invalid UTF-8 from
// a host, must never break persistence, the API or the event sink.
void testUtf8NeverBreaksStateOrApi() {
    check(truncateUtf8("a\xC3\xA9", 2) == "a" && tailUtf8("\xC3\xA9z", 2) == "z",
          "truncation keeps whole code points at both ends");
    check(validUtf8(sanitizeUtf8(std::string("ok\xff\xfe") + "\xC3")) && !validUtf8("\xC3"),
          "invalid UTF-8 is replaced, and detected");
    bool allSafe = true;
    bool allPersisted = true;
    for (int pad = 488; pad <= 500; ++pad) {
        Fixture f;
        f.start("qc01", "manual_hold", "change-utf8-" + std::to_string(pad));
        f.tickUntilState("qc01", "maintenance");
        f.engine->tick();
        const std::string reason = std::string(static_cast<size_t>(pad), 'a') + "\xC3\xA9";  // ends in é
        const auto aborted = f.engine->abort(Json{{"host_id", "qc01"}, {"reason", reason}});
        allSafe &= aborted.status == 202 && strictDumps(f.engine->list()) && strictDumps(f.engine->status("qc01").body);
        for (const auto& event : f.ports.events) allSafe &= strictDumps(event);
        allPersisted &= f.restart() && f.record("qc01").value("abort_requested", false);
    }
    check(allSafe, "an abort reason whose last character straddles the event cut is accepted and every view stays valid UTF-8");
    check(allPersisted, "that abort is persisted and reloads after a restart");

    Fixture g;
    g.ports.hostDrainedResult = StepResult::pending(std::string("busy \xff\xfe"), Json{{"output", std::string("raw \xC3")}});
    g.start("qc01", "reboot", "change-utf8-evidence");
    g.tickUntilState("qc01", "draining");
    g.engine->tick();
    check(validUtf8(readFile(g.statePath)) && strictDumps(g.engine->status("qc01").body) && g.restart() && g.state("qc01") == "draining",
          "invalid UTF-8 in host evidence is persisted as valid UTF-8 and reloads");
}

// Finding 1 (cont.): a state write that fails stops the steps; nothing runs
// ahead of what is on disk.
void testPersistFailureStopsSteps() {
    Fixture f;
    f.ports.hostDrainedResult = StepResult::pending("busy");
    f.start("qc01", "reboot", "change-persist-1");
    f.tickUntilState("qc01", "draining");
    ::chmod(f.dir.c_str(), 0500);
    f.engine->tick();  // commit fails: the step's state cannot be written
    const size_t callsWhileStuck = f.ports.calls.size();
    for (int i = 0; i < 5; ++i) {
        f.engine->tick();
        f.clock.ms += 10000;
    }
    const bool frozen = f.ports.calls.size() == callsWhileStuck && f.engine->list().contains("state_error");
    ::chmod(f.dir.c_str(), 0700);
    check(frozen, "while the state cannot be written, no further external step runs and the error is reported");
    f.ports.hostDrainedResult = StepResult::ok("drained");
    f.runUntilSettled("qc01");
    check(f.record("qc01").value("outcome", std::string{}) == "completed", "once the disk accepts writes again the operation continues");
}

// Finding 1 (cont.): an exception inside a step releases the host for resume.
void testStepExceptionReleasesBusyHost() {
    Fixture f;
    f.ports.healthThrows = 1;
    f.start("qc01", "reboot", "change-throw-1");
    f.tickUntilState("qc01", "rejoining");
    f.engine->tick();  // hostHealth throws inside the step
    bool sawError = false;
    for (const auto& event : f.ports.events) sawError |= event.value("type", std::string{}) == "tick_error";
    const auto resumed = f.engine->resume(Json{{"host_id", "qc01"}});
    check(sawError && resumed.body["data"].value("error", std::string{}) != "step_in_progress",
          "a step that throws is reported and does not leave the host marked busy");
    f.runUntilSettled("qc01");
    check(f.record("qc01").value("outcome", std::string{}) == "completed", "the next tick retries the step and the operation completes");
}

// Finding 2: force needs a refusal, applies to that verb only, and ends when
// the forced call succeeds.
void testForceIsScopedToTheRefusal() {
    {
        Fixture f;
        f.ports.hostUndrainResult = StepResult::failed("the host wrapper reports unhealthy (exit 13)");
        f.start("qc01", "restart_units", "change-force-1", Json{{"units", {"llama-cpp.service"}}});
        f.runUntilSettled("qc01");
        const auto forced = f.engine->resume(Json{{"host_id", "qc01"}, {"force", true}, {"reason", "operator wants it back now"}});
        check(f.record("qc01").value("failure_stage", std::string{}) == "release" && forced.status == 409
                  && forced.body["data"].value("error", std::string{}) == "force_not_applicable",
              "an undrain that failed (exit 13) is not a refusal: force is not accepted");
        check(f.record("qc01").value("force_verb", std::string{"?"}).empty(), "the refused force request changed nothing");
    }
    {
        Fixture f;
        f.ports.undrainScript = {StepResult::refused("refused: slurm node drained by someone else")};
        f.start("qc01", "restart_units", "change-force-2", Json{{"units", {"llama-cpp.service"}}});
        f.runUntilSettled("qc01");
        check(f.record("qc01").value("failure_stage", std::string{}) == "release"
                  && f.record("qc01").value("refused_verb", std::string{}) == "undrain",
              "an undrain refusal (exit 12) stops at release and records the refused verb");
        check(f.engine->resume(Json{{"host_id", "qc01"}, {"force", true}, {"reason", "the other drain was ours too"}}).status == 202,
              "force is accepted right after a refusal");
        f.runUntilSettled("qc01");
        check(f.record("qc01").value("outcome", std::string{}) == "completed" && f.ports.forcedCalls == std::vector<std::string>{"hostUndrain"},
              "force reaches exactly one wrapper call: the refused undrain");
    }
}

// Finding 3: a released operation that left the host drained keeps its slot
// and provides no capacity until an operator confirms the cleanup.
void testReleasedResidualHoldsKeepTheSlot() {
    Fixture f;
    f.config.maxConcurrentHosts = 2;
    f.config.capacityRules = {{"llama-cpp", 2}};
    f.restart();
    f.ports.healthResult = StepResult::pending("not healthy");
    f.start("qc01", "reboot", "change-slot-1");
    f.runUntilSettled("qc01", 30000);
    const auto released = f.engine->abort(Json{{"host_id", "qc01"}, {"reason", "operator takes over by hand"}});
    check(released.status == 200 && !released.body["data"]["still_held"].empty(), "the failed operation is released with residual holds");
    check(f.engine->powerActionBlocker("qc01").empty(), "a released host no longer holds power actions");
    const auto second = f.start("qc02", "reboot", "change-slot-2");
    check(second.status == 409 && second.body["data"].value("error", std::string{}) == "capacity_insufficient",
          "the still-drained host provides no capacity, so another host cannot leave");
    f.config.capacityRules = {};
    f.config.maxConcurrentHosts = 1;
    f.restart();
    const auto busy = f.start("qc02", "reboot", "change-slot-3");
    check(busy.status == 409 && busy.body["data"].value("error", std::string{}) == "maintenance_slot_busy",
          "the residual holds keep the maintenance slot");
    const auto again = f.start("qc01", "reboot", "change-slot-4");
    check(again.status == 409 && again.body["data"].value("error", std::string{}) == "cleanup_unconfirmed",
          "the released host itself cannot start again before the cleanup is confirmed");
    check(f.engine->abort(Json{{"host_id", "qc01"}, {"reason", "undrained and resumed by hand"}, {"confirm_cleanup", true}}).status == 200,
          "an operator confirms the cleanup");
    check(f.start("qc02", "reboot", "change-slot-5").status == 202, "then the slot is free again");
}

// Finding 4: the BMC guard covers every device a controller powers, and a
// host id the inventory does not know is refused.
void testBmcGuardCoversControllerAndInventory() {
    Fixture f;
    f.start("qc01", "manual_hold", "change-bmc-1");
    check(!f.engine->powerActionBlocker("qc02", {"qc01", "qc02"}).empty(),
          "a power action on a sibling of a host under maintenance (same controller) is refused");
    check(f.engine->powerActionBlocker("qc02", {"qc02"}).empty(), "a controller that powers only its own host is unaffected");
    Fixture g;
    g.ports.inventory["qc01"] = "absent";
    const auto absent = g.start("qc01", "reboot", "change-bmc-2");
    check(absent.status == 409 && absent.body["data"].value("error", std::string{}) == "host_not_in_inventory",
          "a host id the device inventory does not know is refused");
    check(g.engine->hostsMissingFromInventory() == std::vector<std::string>{"qc01"}, "configured hosts are validated against the inventory");
    g.ports.inventory["qc01"] = "unavailable";
    check(g.start("qc01", "reboot", "change-bmc-3").status == 503, "an unreadable inventory refuses the start");
    g.ports.inventory["qc01"] = "no_inventory";
    check(g.start("qc01", "reboot", "change-bmc-4").status == 202, "without any inventory (no power actions possible) it may start");
}

// Finding 5: running the action again re-verifies the drain and capacity.
void testResumeActionRechecksDrainAndCapacity() {
    Fixture f;
    f.ports.rebootTakes = false;
    f.start("qc01", "reboot", "change-again-1");
    f.runUntilSettled("qc01", 30000);
    check(f.record("qc01").value("failure_stage", std::string{}) == "reboot_timeout", "the reboot was not taken and failed");
    f.ports.healthy["qc02"] = false;
    f.ports.healthy["qc03"] = false;
    const auto refused = f.engine->resume(Json{{"host_id", "qc01"}, {"from", "action"}});
    check(refused.status == 409 && refused.body["data"].value("error", std::string{}) == "capacity_insufficient"
              && f.record("qc01").value("state", std::string{}) == "failed",
          "running the action again is refused when capacity is now insufficient");
    f.ports.healthy.clear();
    f.ports.rebootTakes = true;
    const int drainedBefore = f.ports.count("hostDrained");
    check(f.engine->resume(Json{{"host_id", "qc01"}, {"from", "action"}}).status == 202, "with capacity back, the action may run again");
    f.runUntilSettled("qc01");
    const auto& c = f.ports.calls;
    size_t lastReboot = 0;
    for (size_t i = 0; i < c.size(); ++i) {
        if (c[i] == "reboot:qc01") lastReboot = i;
    }
    size_t reverify = c.size();
    for (size_t i = 0, seen = 0; i < c.size(); ++i) {
        if (c[i] == "hostDrained:qc01" && ++seen > static_cast<size_t>(drainedBefore)) {
            reverify = i;
            break;
        }
    }
    check(reverify < lastReboot && f.record("qc01").value("outcome", std::string{}) == "completed",
          "the drain is verified again before the action reruns, then the operation completes");
}

// Finding 6: a crash between kubectl cordon and the commit must not make the
// node look cordoned by someone else.
void testKubernetesCordonIsWriteAhead() {
    Fixture f;
    f.ports.throwAfterCordon = true;
    f.start("qc01", "restart_units", "change-cordon-1", Json{{"units", {"llama-cpp.service"}}});
    f.engine->tick();  // cordons, then "dies" before recording it
    check(f.ports.k8sUnschedulable && f.record("qc01")["schedulers"]["kubernetes"].value("status", std::string{}) == "cordon_pending",
          "the cordon intent was recorded before kubectl cordon ran");
    check(f.restart(), "NMC restarts after the crash");
    f.runUntilSettled("qc01");
    check(f.record("qc01").value("outcome", std::string{}) == "completed" && f.ports.count("k8sRelease") == 1 && !f.ports.k8sUnschedulable,
          "after the restart the node is treated as ours and uncordoned at the end");
}

// Finding 7: owners and state contents are checked.
void testOwnerAndStateValidation() {
    check(trustedOwner(0, 1000) && trustedOwner(1000, 1000) && !trustedOwner(1001, 1000),
          "policy and state files must be owned by root or the server's user");
    Fixture f;
    f.start("qc01", "restart_units", "change-owner-1", Json{{"units", {"llama-cpp.service"}}});
    Json state = Json::parse(readFile(f.statePath));
    state["records"][0]["units"] = {"sshd.service; reboot"};
    {
        std::ofstream out(f.statePath, std::ios::trunc);
        out << state.dump();
    }
    check(!f.restart() && !f.engine->powerActionBlocker("qc02").empty(),
          "a state file naming an unsafe unit is refused and every host is held");
}

// Finding 8: lost state is detected, the state stays loadable, and growth is
// bounded.
void testLostStateIsDetected() {
    {
        Fixture f;
        f.start("qc01", "manual_hold", "change-lost-1");
        std::filesystem::remove(f.statePath);
        check(!f.restart(), "a deleted state file is not read as an empty estate once state was written");
        check(!f.engine->powerActionBlocker("qc01").empty() && f.start("qc02", "reboot", "change-lost-2").status == 503,
              "while the state is lost every host is held and nothing starts");
    }
    {
        Fixture f;
        f.config.markerPath = (f.dir / "independent.marker").string();
        f.restart();
        f.start("qc01", "manual_hold", "change-lost-3");
        f.config.statePath = (f.dir / "moved-state.json").string();
        check(!f.restart(), "a changed state path is detected through the marker");
        check(!f.engine->powerActionBlocker("qc03").empty(), "and holds every host");
    }
    {
        Fixture f;
        f.ports.hostDrainedResult = StepResult::ok("drained", Json{{"blob", std::string(15000, 'x')}});
        for (int i = 0; i < 40; ++i) {
            f.start("qc01", "restart_units", "change-grow-" + std::to_string(1000 + i), Json{{"units", {"llama-cpp.service"}}});
            f.runUntilSettled("qc01");
        }
        const std::string content = readFile(f.statePath);
        check(content.size() < 2 * 1024 * 1024 && content.find("\n  ") == std::string::npos && f.restart(),
              "after many operations the compact state stays small and loads");
    }
}

// The state folder appears while the server runs: the lock comes first then,
// and the function stays closed without it.
void testStateFolderThatAppearsLater() {
    struct LaterFixture : Fixture {
        LaterFixture() {
            config.hosts = {makeHost("host-1", "192.0.2.1"), makeHost("host-2", "192.0.2.2")};
            restart();
        }
        /// Restarts the engine with a state folder that need not exist yet.
        void moveState() {
            config.statePath = (dir / "later" / "state.json").string();
            restart();
        }
    };
    {
        LaterFixture f;
        f.moveState();
        check(f.start("host-1", "manual_hold", "change-later-1").status == 503, "nothing starts without the state folder");
        std::filesystem::create_directory(f.dir / "later");
        NMC::Server::StateFileLocks other;
        check(f.start("host-1", "manual_hold", "change-later-2").status == 202
                  && other.take(f.config.statePath).outcome == NMC::Server::StateFileLocks::Outcome::InUse,
              "once the folder is there, the lock is taken and maintenance can start");
    }
    {
        LaterFixture f;
        f.moveState();
        std::filesystem::create_directory(f.dir / "later");
        NMC::Server::StateFileLocks other;
        check(other.take(f.config.statePath).held(), "another server has the lock");
        const auto refused = f.start("host-1", "manual_hold", "change-later-3");
        check(refused.status == 503 && refused.body.value("message", std::string{}).find("already in use by pid") != std::string::npos
                  && !std::filesystem::exists(f.config.statePath),
              "then nothing starts and nothing is written");
    }
    {
        LaterFixture f;
        f.start("host-2", "manual_hold", "change-later-4");
        const std::string state = readFile(f.statePath);
        f.moveState();
        std::filesystem::create_directory(f.dir / "later");
        std::filesystem::copy_file(f.statePath, f.config.statePath);
        const auto refused = f.start("host-1", "manual_hold", "change-later-5");
        check(refused.status == 503 && readFile(f.config.statePath) == state,
              "state that appeared after the start is never overwritten");
        check(!f.engine->powerActionBlocker("host-2").empty() && f.start("host-1", "manual_hold", "change-later-6").status == 503,
              "until the restart every host is held, because that state is not loaded");
    }
    if (::geteuid() == 0) {
        std::cout << "skip state that can be read but not written: root may write everywhere\n";
        return;
    }
    {
        LaterFixture f;
        f.ports.hostDrainedResult = StepResult::pending("busy");
        f.start("host-1", "manual_hold", "change-later-7");
        std::filesystem::create_directory(f.dir / "later");
        std::filesystem::copy_file(f.statePath, f.dir / "later" / "state.json");
        ::chmod((f.dir / "later" / "state.json").c_str(), 0600);
        ::chmod((f.dir / "later").c_str(), 0500);
        f.moveState();
        f.ports.calls.clear();
        f.engine->tick();
        check(f.ports.calls.empty(), "no step runs on state that cannot be locked");
        check(!f.engine->powerActionBlocker("host-1").empty(), "but its open operations still hold their hosts");
        ::chmod((f.dir / "later").c_str(), 0700);
        f.engine->tick();
        check(f.ports.calls.empty() && f.engine->list().contains("state_error"),
              "when it can be written later, it must first be loaded again");
    }
}

// Finding 9: the runner never signals a reaped pid, kills what it started on
// a timeout, and lock-busy is Pending, never a second run.
void testProcessRunnerAndHostLock() {
    const auto started = std::chrono::steady_clock::now();
    const ProcessResult orphan = runProcess({"/bin/sh", "-c", "sleep 4 & echo done"}, 10000);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    check(orphan.exitCode == 0 && !orphan.timedOut && orphan.out.find("done") != std::string::npos
              && elapsed < std::chrono::milliseconds(3500),
          "a finished command whose child keeps the pipe open is not a timeout");
    char pattern[] = "/tmp/nmc-host-maintenance-proc-XXXXXX";
    const std::string dir = ::mkdtemp(pattern) ? pattern : "/tmp";
    const std::string pidFile = dir + "/pid";
    const ProcessResult slow = runProcess({"/bin/sh", "-c", "sleep 30 & echo $! > " + pidFile + "; wait"}, 500);
    int pid = 0;
    {
        std::ifstream in(pidFile);
        in >> pid;
    }
    bool gone = false;
    for (int i = 0; i < 30 && pid > 0 && !gone; ++i) {
        gone = ::kill(pid, 0) != 0;
        if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    check(slow.timedOut && gone, "a timeout kills the command's whole process group");
    const ProcessResult bytes = runProcess({"/bin/sh", "-c", "printf 'ok\\377\\376'"}, 5000);
    check(validUtf8(bytes.out) && bytes.out.rfind("ok", 0) == 0, "captured output is valid UTF-8");

    // A stand-in for ssh: records the remote command and reports the host
    // lock as busy (flock -E 75). Nothing leaves this machine.
    const std::string fakeSsh = dir + "/fake-ssh";
    const std::string argsFile = dir + "/args";
    {
        std::ofstream script(fakeSsh);
        script << "#!/bin/sh\nfor a in \"$@\"; do last=$a; done\nprintf '%s\\n' \"$last\" >> " << argsFile << "\nexit 75\n";
    }
    ::chmod(fakeSsh.c_str(), 0700);
    AdapterConfig adapters;
    adapters.sshPath = fakeSsh;
    adapters.sshIdentityFile = dir + "/id";
    adapters.sshKnownHostsFile = dir + "/known_hosts";
    EstatePorts estate(adapters, {});
    const HostConfig host = makeHost("qc01", "192.0.2.10");
    const StepResult reboot = estate.reboot(host);
    const StepResult restart = estate.restartUnits(host, {"llama-cpp.service"});
    const StepResult upgrade = estate.applyUpgrades(host);
    check(reboot.outcome == StepResult::Outcome::Pending && reboot.evidence.value("lock_busy", false)
              && restart.outcome == StepResult::Outcome::Pending && upgrade.outcome == StepResult::Outcome::Pending,
          "reboot, unit restarts and apt report a busy host lock as Pending");
    check(readFile(argsFile).find("/usr/bin/sudo -n /usr/bin/flock -n -E 75 /run/lock/swarmhpc-service-hook.lock /usr/bin/systemctl reboot")
              != std::string::npos,
          "they run under the host-wide lock the SwarmHPC wrapper shares");
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);

    Fixture f;
    f.ports.rebootScript = {StepResult::pending("another run holds the host lock", Json{{"lock_busy", true}})};
    f.start("qc01", "reboot", "change-lock-1");
    f.runUntilSettled("qc01");
    bool deferred = false;
    for (const auto& event : f.ports.events) deferred |= event.value("type", std::string{}) == "reboot_deferred";
    check(f.record("qc01").value("outcome", std::string{}) == "completed" && f.ports.count("reboot") == 2 && deferred,
          "a reboot that met a busy host lock is retried, not counted as issued");
    Fixture g;
    g.ports.restartScript = {StepResult::pending("no answer", Json{{"in_flight", true}}), StepResult::pending("locked", Json{{"lock_busy", true}})};
    g.start("qc01", "restart_units", "change-lock-2", Json{{"units", {"llama-cpp.service"}}});
    g.runUntilSettled("qc01");
    check(g.record("qc01").value("outcome", std::string{}) == "completed" && g.ports.count("restartUnits") == 3,
          "a unit restart still in flight is waited for, then completes");
}
} // namespace

int main() {
    testHappyPathReboot();
    testDrainTimeoutRollsBack();
    testHealthFailureStopsWithoutUndrainLoop();
    testUnhealthyUnitsFailAfterBoundedUndrain();
    testRollbackWaitsForUndrain();
    testRollbackSurvivesRestart();
    testDrainRefusalEscalates();
    testAbortOfFailedOperationReleasesWithoutTouchingHost();
    testOneHostAtATime();
    testCapacityRefusal();
    testWatchdogSuppressedDuringMaintenance();
    testPersistenceAcrossRestart();
    testCorruptStateHoldsEverything();
    testPreExistingDrainIsLeftAlone();
    testAbortDuringDrainRollsBack();
    testManualHoldAndUpgradeReboot();
    testValidationAndPersistFailure();
    testAutomationIsOptIn();
    testConfigParsing();
    testProcessRunnerBounds();
    testUtf8NeverBreaksStateOrApi();
    testPersistFailureStopsSteps();
    testStepExceptionReleasesBusyHost();
    testForceIsScopedToTheRefusal();
    testReleasedResidualHoldsKeepTheSlot();
    testBmcGuardCoversControllerAndInventory();
    testResumeActionRechecksDrainAndCapacity();
    testKubernetesCordonIsWriteAhead();
    testOwnerAndStateValidation();
    testLostStateIsDetected();
    testStateFolderThatAppearsLater();
    testProcessRunnerAndHostLock();
    if (failures) {
        std::cout << failures << " host maintenance check(s) failed\n";
        return 1;
    }
    std::cout << "all host maintenance checks passed\n";
    return 0;
}
