#ifndef NMC_COMMANDS_DEPLOY_COMMANDS_H
#define NMC_COMMANDS_DEPLOY_COMMANDS_H

#include "BaseCommand.h"

namespace NMC::Commands {

// nmc deploy: run allowlisted SwarmHPC site playbooks through Continuum's
// deploy runner (nmc_server /deploy/*, docs/DEPLOY.md).
class DeployCommand : public BaseCommand {
public:
    explicit DeployCommand(std::shared_ptr<NMC::Core::CloudAPIClient> client);
    int execute(const std::map<std::string, std::string>& parsedFlags,
                const std::vector<std::string>& parsedArgs,
                const CLI::GlobalFlags& globalFlags) override;
};

} // namespace NMC::Commands

#endif // NMC_COMMANDS_DEPLOY_COMMANDS_H
