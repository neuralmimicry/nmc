#include "HostCommands.h"

#include <nlohmann/json.hpp>

#include <iostream>
#include <sstream>

namespace NMC::Commands {

namespace {
std::string flagValue(const std::map<std::string, std::string>& flags, const std::string& name) {
    const auto it = flags.find(name);
    return it == flags.end() ? std::string{} : it->second;
}

bool flagSet(const std::map<std::string, std::string>& flags, const std::string& name) {
    const auto it = flags.find(name);
    return it != flags.end() && (it->second == "1" || it->second == "true");
}

std::vector<std::string> splitUnits(const std::string& value) {
    std::vector<std::string> units;
    std::stringstream stream(value);
    std::string item;
    while (std::getline(stream, item, ',')) {
        const auto start = item.find_first_not_of(" \t");
        if (start == std::string::npos) continue;
        const auto end = item.find_last_not_of(" \t");
        units.push_back(item.substr(start, end - start + 1));
    }
    return units;
}
} // namespace

HostCommand::HostCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("host", "Whole-host operations such as planned maintenance", std::move(client)) {
    usage = "nmc host [command]";
}

int HostCommand::execute(const std::map<std::string, std::string>&, const std::vector<std::string>&, const CLI::GlobalFlags&) {
    printHelp();
    return 0;
}

HostMaintenanceCommand::HostMaintenanceCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("maintenance", "Drain a host, maintain it (restart units, reboot, upgrade, hold), then rejoin it", std::move(client)) {
    usage = "nmc host maintenance [start|status|abort|resume|list]";
}

int HostMaintenanceCommand::execute(const std::map<std::string, std::string>&, const std::vector<std::string>&, const CLI::GlobalFlags&) {
    printHelp();
    return 0;
}

HostMaintenanceStartCommand::HostMaintenanceStartCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("start", "Start planned maintenance on one host (needs continuum:control)", std::move(client)) {
    usage = "nmc host maintenance start --host <id> --action <restart_units|reboot|upgrade|manual_hold> --reason <text> --request-id <id> [--units a.service,b.service] [--dry-run]";
    examples = "nmc host maintenance start --host qc03 --action upgrade --reason 'kernel 6.8 security update' --request-id chg-2026-12-10-qc03 --dry-run\n"
               "nmc host maintenance start --host qc03 --action reboot --reason 'kernel 6.8 security update' --request-id chg-2026-12-10-qc03";
    addFlag(CLI::Flag("H", "host", "Host id from the maintenance configuration (the device inventory id)", CLI::FlagType::String, true));
    addFlag(CLI::Flag("a", "action", "restart_units, reboot, upgrade or manual_hold", CLI::FlagType::String, true));
    addFlag(CLI::Flag("r", "reason", "Why (8-512 characters; recorded in Slurm, events and history)", CLI::FlagType::String, true));
    addFlag(CLI::Flag("i", "request-id", "Idempotency key (8-128 safe characters); repeat it to retry safely", CLI::FlagType::String, false));
    addFlag(CLI::Flag("u", "units", "Comma-separated units for restart_units (each must be configured for the host)", CLI::FlagType::String, false));
    addFlag(CLI::Flag("n", "dry-run", "Report blockers, capacity and the exact commands without starting", CLI::FlagType::Bool, false));
}

int HostMaintenanceStartCommand::execute(const std::map<std::string, std::string>& parsedFlags,
                                          const std::vector<std::string>& parsedArgs,
                                          const CLI::GlobalFlags& globalFlags) {
    if (!validateArguments(parsedArgs) || !validateFlags(parsedFlags)) return 1;
    nlohmann::json request{{"host_id", flagValue(parsedFlags, "host")},
                           {"action", flagValue(parsedFlags, "action")},
                           {"reason", flagValue(parsedFlags, "reason")}};
    const bool dryRun = flagSet(parsedFlags, "dry-run");
    const std::string requestId = flagValue(parsedFlags, "request-id");
    if (requestId.empty() && !dryRun) {
        std::cerr << "Error: --request-id is required unless --dry-run is given." << std::endl;
        return 1;
    }
    if (!requestId.empty()) request["request_id"] = requestId;
    if (dryRun) request["dry_run"] = true;
    const std::string units = flagValue(parsedFlags, "units");
    if (!units.empty()) request["units"] = splitUnits(units);
    const auto response = apiClient->startHostMaintenance(request);
    printOutput(response, globalFlags);
    return response.success ? 0 : 1;
}

HostMaintenanceStatusCommand::HostMaintenanceStatusCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("status", "Show one host's maintenance state, steps, evidence and history", std::move(client)) {
    usage = "nmc host maintenance status --host <id>";
    examples = "nmc host maintenance status --host qc03";
    addFlag(CLI::Flag("H", "host", "Host id from the maintenance configuration", CLI::FlagType::String, true));
}

int HostMaintenanceStatusCommand::execute(const std::map<std::string, std::string>& parsedFlags,
                                           const std::vector<std::string>& parsedArgs,
                                           const CLI::GlobalFlags& globalFlags) {
    if (!validateArguments(parsedArgs) || !validateFlags(parsedFlags)) return 1;
    const auto response = apiClient->getHostMaintenanceStatus(flagValue(parsedFlags, "host"));
    printOutput(response, globalFlags);
    return response.success ? 0 : 1;
}

HostMaintenanceAbortCommand::HostMaintenanceAbortCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("abort", "Abort maintenance: roll back a drain, or release a failed operation as it stands", std::move(client)) {
    usage = "nmc host maintenance abort --host <id> --reason <text> [--maintenance-id <id>] [--confirm-cleanup]";
    examples = "nmc host maintenance abort --host qc03 --reason 'postponed: training run started'\n"
               "nmc host maintenance abort --host qc03 --confirm-cleanup --reason 'undrained and uncordoned by hand'";
    addFlag(CLI::Flag("H", "host", "Host id", CLI::FlagType::String, true));
    addFlag(CLI::Flag("r", "reason", "Why (8-512 characters)", CLI::FlagType::String, true));
    addFlag(CLI::Flag("m", "maintenance-id", "Only abort this operation (guards against a newer one)", CLI::FlagType::String, false));
    addFlag(CLI::Flag("c", "confirm-cleanup",
                      "After releasing a failed operation: confirm that what it left drained or cordoned was undone, "
                      "which frees its maintenance slot", CLI::FlagType::Bool, false));
}

int HostMaintenanceAbortCommand::execute(const std::map<std::string, std::string>& parsedFlags,
                                          const std::vector<std::string>& parsedArgs,
                                          const CLI::GlobalFlags& globalFlags) {
    if (!validateArguments(parsedArgs) || !validateFlags(parsedFlags)) return 1;
    nlohmann::json request{{"host_id", flagValue(parsedFlags, "host")}, {"reason", flagValue(parsedFlags, "reason")}};
    const std::string maintenanceId = flagValue(parsedFlags, "maintenance-id");
    if (!maintenanceId.empty()) request["maintenance_id"] = maintenanceId;
    if (flagSet(parsedFlags, "confirm-cleanup")) request["confirm_cleanup"] = true;
    const auto response = apiClient->abortHostMaintenance(request);
    printOutput(response, globalFlags);
    return response.success ? 0 : 1;
}

HostMaintenanceResumeCommand::HostMaintenanceResumeCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("resume", "Resume a failed operation or end a manual hold", std::move(client)) {
    usage = "nmc host maintenance resume --host <id> [--from rejoin|action|rollback] [--force --reason <text>] [--maintenance-id <id>]";
    examples = "nmc host maintenance resume --host qc03\n"
               "nmc host maintenance resume --host qc03 --from action\n"
               "nmc host maintenance resume --host sm00 --from rollback\n"
               "nmc host maintenance resume --host sm00 --force --reason 'owner approved stopping the Webots world for the GPU swap'";
    addFlag(CLI::Flag("H", "host", "Host id", CLI::FlagType::String, true));
    addFlag(CLI::Flag("f", "from", "After an action failure: rejoin (default) or action (run it again); after a refused drain: rollback", CLI::FlagType::String, false));
    addFlag(CLI::Flag("F", "force", "Operator override of the wrapper's last refusal (exit 12) for that one drain or undrain; busy and failover checks still apply", CLI::FlagType::Bool, false));
    addFlag(CLI::Flag("r", "reason", "Why the override is safe (8-512 characters; required with --force)", CLI::FlagType::String, false));
    addFlag(CLI::Flag("m", "maintenance-id", "Only resume this operation", CLI::FlagType::String, false));
}

int HostMaintenanceResumeCommand::execute(const std::map<std::string, std::string>& parsedFlags,
                                           const std::vector<std::string>& parsedArgs,
                                           const CLI::GlobalFlags& globalFlags) {
    if (!validateArguments(parsedArgs) || !validateFlags(parsedFlags)) return 1;
    nlohmann::json request{{"host_id", flagValue(parsedFlags, "host")}};
    const std::string from = flagValue(parsedFlags, "from");
    if (!from.empty()) request["from"] = from;
    if (flagSet(parsedFlags, "force")) {
        const std::string reason = flagValue(parsedFlags, "reason");
        if (reason.empty()) {
            std::cerr << "Error: --force needs --reason." << std::endl;
            return 1;
        }
        request["force"] = true;
        request["reason"] = reason;
    }
    const std::string maintenanceId = flagValue(parsedFlags, "maintenance-id");
    if (!maintenanceId.empty()) request["maintenance_id"] = maintenanceId;
    const auto response = apiClient->resumeHostMaintenance(request);
    printOutput(response, globalFlags);
    return response.success ? 0 : 1;
}

HostMaintenanceListCommand::HostMaintenanceListCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("list", "List configured hosts, open operations, metrics and recent events", std::move(client)) {
    usage = "nmc host maintenance list";
    examples = "nmc host maintenance list --output json";
}

int HostMaintenanceListCommand::execute(const std::map<std::string, std::string>& parsedFlags,
                                         const std::vector<std::string>& parsedArgs,
                                         const CLI::GlobalFlags& globalFlags) {
    if (!validateArguments(parsedArgs) || !validateFlags(parsedFlags)) return 1;
    const auto response = apiClient->listHostMaintenance();
    printOutput(response, globalFlags);
    return response.success ? 0 : 1;
}

} // namespace NMC::Commands
