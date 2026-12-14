#ifndef NMC_HOST_COMMANDS_H
#define NMC_HOST_COMMANDS_H

#include "BaseCommand.h"

namespace NMC::Commands {

/** Parent command for whole-host operations. */
class HostCommand : public BaseCommand {
public:
    explicit HostCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

/** Planned maintenance: drain a host, maintain it, rejoin, rebalance. */
class HostMaintenanceCommand : public BaseCommand {
public:
    explicit HostMaintenanceCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

class HostMaintenanceStartCommand : public BaseCommand {
public:
    explicit HostMaintenanceStartCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    /** Start (or dry-run) maintenance on one configured host. */
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

class HostMaintenanceStatusCommand : public BaseCommand {
public:
    explicit HostMaintenanceStatusCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

class HostMaintenanceAbortCommand : public BaseCommand {
public:
    explicit HostMaintenanceAbortCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

class HostMaintenanceResumeCommand : public BaseCommand {
public:
    explicit HostMaintenanceResumeCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

class HostMaintenanceListCommand : public BaseCommand {
public:
    explicit HostMaintenanceListCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

} // namespace NMC::Commands

#endif // NMC_HOST_COMMANDS_H
