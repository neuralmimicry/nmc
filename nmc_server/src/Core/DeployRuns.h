// DeployRuns.h
// Release: run an allowlisted SwarmHPC site playbook through the estate's
// deploy runner.
//
// The server never runs Ansible and never sees the secret store. It writes a
// small request file into the runner's queue; the runner (a separate systemd
// service and user that owns the SwarmHPC checkout, the secret store and the
// estate SSH key) checks the request against the same allowlist, runs the
// playbook and writes a status file and a log beside it. This module only
// reads the allowlist, writes requests and reads statuses and logs. It
// depends on the C++ standard library, POSIX file calls and nlohmann::json.
//
// Spool layout (shared contract with the runner, see docs/DEPLOY.md):
//   <spool>/queue/<id>.json        a request, written by the server
//   <spool>/runs/<id>/status.json  written by the runner
//   <spool>/runs/<id>/log.txt      ansible-playbook output, written by the runner
#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace NMC::Server::DeployRuns {

using Json = nlohmann::json;

/// One playbook callers may run, by name.
struct Playbook {
    std::string name;        ///< [a-z0-9][a-z0-9-]{0,62}
    std::string file;        ///< a *.yml file name in the Ansible directory, no path
    std::string description;
};

struct Config {
    bool enabled{false};                                   ///< NMC_DEPLOY_ENABLED=true
    std::string spoolDir{"/var/lib/nmc-deploy"};           ///< NMC_DEPLOY_SPOOL_DIR
    std::string allowlistPath{"/etc/nmc/deploy-playbooks.json"}; ///< NMC_DEPLOY_PLAYBOOKS
    size_t maxQueued{10};
    std::vector<Playbook> playbooks;
};

/// Parse the allowlist document's "playbooks" object:
///   {"playbooks": {"day2day": {"file": "continuum_tenant_day2day_site.yml",
///                              "description": "..."}}}
/// Other top-level keys belong to the runner and are ignored here.
bool parseAllowlist(const Json& document, std::vector<Playbook>& out, std::string& error);

bool validPlaybookName(const std::string& name);
bool validPlaybookFile(const std::string& file);
/// Run ids sort by time: 20261216T093000Z-1a2b3c4d.
bool validRunId(const std::string& id);
std::string newRunId(int64_t epochMs, uint32_t random);

/// Replace invalid UTF-8 with U+FFFD, so a response can always be serialised.
std::string sanitizeUtf8(const std::string& value);

struct Response {
    int status{200};
    Json body;
};

class Queue {
public:
    explicit Queue(Config config);

    const Config& config() const { return config_; }

    /// The allowlisted playbooks.
    Response playbooks() const;
    /// Queue a run. Body: {"playbook": "<name>", "apply": false}. Without
    /// "apply": true the runner uses --check --diff (a rehearsal).
    Response submit(const Json& request, const std::string& requester, int64_t nowMs, uint32_t random) const;
    /// Queued and finished runs, newest first.
    Response runs(size_t limit) const;
    /// One run's request and status.
    Response run(const std::string& id) const;
    /// The last @p maxBytes of one run's log.
    Response log(const std::string& id, size_t maxBytes) const;

private:
    Config config_;
    const Playbook* find(const std::string& name) const;
    std::string queueDir() const;
    std::string runsDir() const;
};

} // namespace NMC::Server::DeployRuns
