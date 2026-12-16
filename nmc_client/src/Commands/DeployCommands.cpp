#include "DeployCommands.h"

#include <regex>
#include <utility>

#include <nlohmann/json.hpp>

namespace NMC::Commands {

namespace {

std::string flagValue(const std::map<std::string, std::string>& flags, const std::string& name) {
    const auto found = flags.find(name);
    return found == flags.end() ? std::string() : found->second;
}

bool isPlaybookName(const std::string& value) {
    static const std::regex pattern(R"(^[a-z0-9][a-z0-9-]{0,62}$)");
    return std::regex_match(value, pattern);
}

bool isDeployRunId(const std::string& value) {
    static const std::regex pattern(R"(^[0-9]{8}T[0-9]{6}Z-[0-9a-f]{8}$)");
    return std::regex_match(value, pattern);
}

int printInputError(const std::string& message, const CLI::GlobalFlags& globalFlags) {
    Models::CloudResponse response;
    response.success = false;
    response.message = message;
    response.data = nlohmann::json::object();
    response.statusCode = 400;
    BaseCommand::printOutput(response, globalFlags);
    return 1;
}

} // namespace

DeployCommand::DeployCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client)
    : BaseCommand("deploy", "Run allowlisted SwarmHPC site playbooks through Continuum's deploy runner", std::move(client)) {
    usage = "nmc deploy <playbooks|run|runs|status|log> [name|run-id] [flags]";
    addArgument(CLI::Argument("operation", "Operation: playbooks, run, runs, status or log", true, 0));
    addArgument(CLI::Argument("target", "Playbook name (run) or run id (status, log)", false, 1));
    examples =
            "nmc deploy playbooks\n"
            "nmc deploy run day2day            # a --check rehearsal\n"
            "nmc deploy run day2day --apply    # deploy for real\n"
            "nmc deploy runs [--limit 20]\n"
            "nmc deploy status 20261216T093000Z-1a2b3c4d\n"
            "nmc deploy log 20261216T093000Z-1a2b3c4d";
    addFlag(CLI::Flag("a", "apply", "Deploy for real instead of a --check rehearsal", CLI::FlagType::Bool, false));
    addFlag(CLI::Flag("l", "limit", "How many runs to list (1-200)", CLI::FlagType::String, false));
}

int DeployCommand::execute(const std::map<std::string, std::string>& parsedFlags,
                           const std::vector<std::string>& parsedArgs,
                           const CLI::GlobalFlags& globalFlags) {
    if (!validateFlags(parsedFlags)) {
        return 1;
    }
    if (parsedArgs.empty()) {
        printHelp();
        return 0;
    }
    const std::string& operation = parsedArgs.front();
    const std::string target = parsedArgs.size() > 1 ? parsedArgs[1] : std::string();
    if (parsedArgs.size() > 2) {
        return printInputError("Too many arguments; see nmc deploy --help.", globalFlags);
    }

    Models::CloudResponse response;
    if (operation == "playbooks") {
        response = apiClient->getDeployPlaybooks();
    } else if (operation == "run") {
        if (!isPlaybookName(target)) {
            return printInputError("Name an allowlisted playbook (see nmc deploy playbooks).", globalFlags);
        }
        const std::string apply = flagValue(parsedFlags, "apply");
        response = apiClient->queueDeployRun(target, apply == "true" || apply == "1");
    } else if (operation == "runs") {
        const std::string limit = flagValue(parsedFlags, "limit");
        if (!limit.empty() && !std::regex_match(limit, std::regex(R"(^[0-9]{1,3}$)"))) {
            return printInputError("--limit must be a number from 1 to 200.", globalFlags);
        }
        response = apiClient->getDeployRuns(limit);
    } else if (operation == "status" || operation == "log") {
        if (!isDeployRunId(target)) {
            return printInputError("Give a run id such as 20261216T093000Z-1a2b3c4d (see nmc deploy runs).", globalFlags);
        }
        response = operation == "status" ? apiClient->getDeployRun(target) : apiClient->getDeployRunLog(target);
    } else {
        return printInputError("Operation must be playbooks, run, runs, status or log.", globalFlags);
    }

    printOutput(response, globalFlags);
    return response.success ? 0 : 1;
}

} // namespace NMC::Commands
