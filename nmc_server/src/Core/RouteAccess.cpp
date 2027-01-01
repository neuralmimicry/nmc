// RouteAccess.cpp
// The route table behind RouteAccess::requirementFor (G5). Keep one rule per
// registered route, in the same order as the registrations; the unit test in
// tests/unit/route_access_test.cpp checks that every registration has a rule
// and that no rule asks for less than the route needed before G5.

#include "RouteAccess.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <unordered_map>

namespace NMC::Server::RouteAccess {

    namespace {
        // The 18 writes and one read that G5 raised to continuum:control
        // carry their old level in the last column, for the warn phase.
        const std::vector<Rule> kRules = {
                // APIRoutes_DocsAuth.cpp: login pages, static dashboard
                // assets and health run without the guard. /auth/session runs
                // the guard but needs no service claim.
                {"GET", "/", false, "", "", ""},
                {"GET", "/index.html", false, "", "", ""},
                {"GET", "/docs", false, "", "", ""},
                {"GET", "/login", false, "", "", ""},
                {"POST", "/auth/login", false, "", "", ""},
                {"GET", "/auth/session", false, "", "", ""},
                {"GET", R"(^/services/health/monitoring/?$)", true, "", "", ""},
                {"GET", R"(^/services/health/monitoring/index\.html$)", true, "", "", ""},
                {"GET", R"(^/services/health/monitoring/login/?$)", true, "", "", ""},
                {"GET", R"(^/services/health/monitoring/(dashboard\.css|dashboard\.js|service-access\.js|auth\.js|style\.css)$)", true, "", "", ""},
                {"GET", R"(^/services/health/monitoring/public/([A-Za-z0-9._-]+)$)", true, "", "", ""},
                {"POST", R"(^/services/health/monitoring/auth/login/?$)", true, "", "", ""},
                {"GET", R"(^/services/health/monitoring/auth/session/?$)", true, "", "", ""},
                {"GET", "/logout", false, "", "", ""},
                {"GET", "/platform/products", false, "continuum", "observe", ""},
                {"GET", "/health", false, "", "", ""},
                {"GET", "/server/version", false, "continuum", "observe", ""},

                // APIRoutes_DomainCrud.cpp
                {"GET", "/devices/inventory", false, "continuum", "observe", ""},
                {"GET", "/devices/recovery-history", false, "continuum", "observe", ""},
                {"GET", "/devices/dhcp", false, "continuum", "observe", ""},
                {"GET", "/devices/home-assistant", false, "continuum", "observe", ""},
                {"GET", "/devices/home-assistant/reconciliation", false, "continuum", "observe", ""},
                {"GET", "/devices/controllers/diagnostics", false, "continuum", "observe", ""},
                {"POST", "/devices/controllers/actions", false, "continuum", "control", ""},
                {"POST", "/devices/controllers/event-subscriptions", false, "continuum", "control", ""},
                {"POST", "/bucket/create", false, "continuum", "control", "use"},
                {"DELETE", R"(/bucket/delete/(.*))", true, "continuum", "control", "use"},
                {"GET", R"(/bucket/get/(.*))", true, "continuum", "observe", ""},
                {"GET", "/bucket/list", false, "continuum", "observe", ""},
                {"GET", "/bucket/list-locations", false, "continuum", "observe", ""},
                {"GET", "/bucket/list-types", false, "continuum", "observe", ""},
                {"POST", R"(/bucket/reset-key/(.*))", true, "continuum", "control", "use"},
                {"GET", "/connections/status", false, "continuum", "control", ""},
                {"POST", "/connections/make", false, "continuum", "control", ""},
                {"DELETE", R"(^/connections/([^/]+)$)", true, "continuum", "control", ""},
                {"GET", "/connections", false, "continuum", "control", ""},
                {"POST", "/connections/select", false, "continuum", "control", ""},
                {"POST", "/k8s/create", false, "continuum", "control", "use"},
                {"DELETE", R"(/k8s/delete/(.*))", true, "continuum", "control", "use"},
                {"GET", R"(/k8s/get/(.*))", true, "continuum", "observe", ""},
                {"GET", R"(/k8s/details/(.*))", true, "continuum", "observe", ""},
                // A cluster kubeconfig is an admin credential, as for
                // /vcluster/get-config/ (NMC-G06).
                {"GET", R"(/k8s/get-config/(.*))", true, "continuum", "control", "observe"},
                {"GET", "/k8s/list", false, "continuum", "observe", ""},
                {"GET", "/k8s/list-locations", false, "continuum", "observe", ""},
                {"GET", "/k8s/healthz", false, "continuum", "observe", ""},
                {"GET", "/k8s/node-resources", false, "continuum", "observe", ""},
                {"GET", "/k8s/deployment/recovery-status", false, "continuum", "observe", ""},
                {"POST", "/k8s/deployment/restart", false, "continuum", "control", ""},
                {"POST", R"(/k8s/resume/(.*))", true, "continuum", "control", "use"},
                {"POST", R"(/k8s/suspend/(.*))", true, "continuum", "control", "use"},
                // Creating or changing a vcluster runs a caller-chosen workload
                // with namespaced RBAC through Continuum's cluster credentials,
                // and get-config returns the vcluster admin kubeconfig, so both
                // need control (NMC-G06). Read-only views stay observe.
                {"POST", "/vcluster/create", false, "continuum", "control", ""},
                {"DELETE", R"(/vcluster/delete/(.*))", true, "continuum", "control", ""},
                {"GET", R"(/vcluster/get/(.*))", true, "continuum", "observe", ""},
                {"GET", "/vcluster/list", false, "continuum", "observe", ""},
                {"GET", R"(/vcluster/get-config/(.*))", true, "continuum", "control", ""},
                {"POST", R"(/vcluster/pause/(.*))", true, "continuum", "control", ""},
                {"POST", R"(/vcluster/resume/(.*))", true, "continuum", "control", ""},
                {"POST", R"(/vcluster/backup/(.*))", true, "continuum", "control", ""},
                {"POST", "/vcluster/restore", false, "continuum", "control", ""},
                {"POST", R"(/vcluster/upgrade/(.*))", true, "continuum", "control", ""},
                {"GET", R"(/vcluster/config/(.*))", true, "continuum", "observe", ""},
                {"PUT", R"(/vcluster/config/(.*))", true, "continuum", "control", ""},
                {"GET", R"(/vcluster/metrics/(.*))", true, "continuum", "observe", ""},
                {"GET", R"(/vcluster/health/(.*))", true, "continuum", "observe", ""},
                {"GET", R"(/vcluster/resources/(.*))", true, "continuum", "observe", ""},
                {"POST", "/model/upload", false, "continuum", "control", "use"},
                {"POST", "/ssh/create", false, "continuum", "control", "use"},
                {"DELETE", R"(/ssh/delete/(.*))", true, "continuum", "control", "use"},
                {"GET", R"(/ssh/get/(.*))", true, "continuum", "observe", ""},
                {"GET", "/ssh/list", false, "continuum", "observe", ""},

                // APIRoutes_ReleaseOperate.cpp
                {"GET", "/providers/compute", false, "continuum", "observe", ""},
                {"GET", "/providers/compute/instances", false, "continuum", "observe", ""},
                {"POST", "/providers/compute/instances/create", false, "continuum", "control", ""},
                {"POST", "/providers/compute/instances/action", false, "continuum", "control", ""},
                {"GET", R"(/providers/compute/jobs/([0-9a-f]{32}))", true, "continuum", "observe", ""},
                {"GET", "/k8s/refiner/status", false, "continuum", "observe", ""},
                {"GET", "/k8s/workload/logs", false, "continuum", "control", ""},
                {"GET", "/k8s/deployment/status", false, "continuum", "observe", ""},
                {"GET", "/k8s/deployment/events", false, "continuum", "observe", ""},
                {"GET", "/k8s/statefulset/status", false, "continuum", "observe", ""},
                {"POST", "/k8s/deployment/image-rollout", false, "continuum", "control", ""},
                {"POST", "/k8s/octobot/configuration", false, "continuum", "control", ""},
                {"POST", "/k8s/aarnn/fpv-storage", false, "continuum", "control", ""},
                {"POST", "/k8s/refiner/scale", false, "continuum", "control", ""},
                {"POST", "/vm/create", false, "continuum", "control", "use"},
                {"DELETE", R"(/vm/delete/(.*))", true, "continuum", "control", "use"},
                {"GET", R"(/vm/get/(.*))", true, "continuum", "observe", ""},
                {"GET", "/vm/list", false, "continuum", "observe", ""},
                {"GET", "/vm/list-locations", false, "continuum", "observe", ""},
                {"GET", "/vm/list-os", false, "continuum", "observe", ""},
                {"GET", "/vm/list-sku", false, "continuum", "observe", ""},
                {"POST", R"(/vm/restart/(.*))", true, "continuum", "control", "use"},
                {"POST", R"(/vm/resume/(.*))", true, "continuum", "control", "use"},
                {"POST", R"(/vm/suspend/(.*))", true, "continuum", "control", "use"},
                {"POST", "/node/recruit", false, "continuum", "control", ""},

                // APIRoutes_DomainProxy.cpp
                {"GET", "/aarnn/endpoints", false, "aarnn", "observe", ""},
                {"GET", "/aarnn/inventory", false, "aarnn", "observe", ""},
                {"GET", "/aarnn/runtime/resources", false, "aarnn", "observe", ""},
                // The runtime plane carries brain I/O (use); the control plane
                // and any other plane change the network (control).
                {"POST", "/aarnn/proxy/runtime", false, "aarnn", "use", ""},
                {"POST", "/aarnn/proxy/control", false, "aarnn", "control", ""},
                {"POST", R"(^/aarnn/proxy/([^/]+)$)", true, "aarnn", "control", ""},
                // gail_trading also accepts the caller's gail claim
                // (claimsAllowRoute).
                {"GET", "/gail/trading/overview", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/status", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/portfolio", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/positions", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/history", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/logs", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/exchanges", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/currencies", false, "gail_trading", "observe", ""},
                {"GET", "/gail/trading/config", false, "gail_trading", "observe", ""},
                {"POST", "/gail/trading/config", false, "gail_trading", "control", ""},
                {"POST", "/gail/trading/pause", false, "gail_trading", "control", ""},
                {"POST", "/gail/trading/resume", false, "gail_trading", "control", ""},
                {"POST", "/gail/trading/override", false, "gail_trading", "control", ""},
                {"POST", "/gail/trading/evaluate", false, "gail_trading", "control", ""},
                {"GET", "/gail/status/api-issues", false, "continuum", "observe", ""},
                {"GET", "/gail/status/training", false, "continuum", "observe", ""},
                // Cluster requests provision through the provider APIs.
                {"GET", "/openshift/resources", false, "continuum", "observe", ""},
                {"GET", "/openshift/clusters", false, "continuum", "observe", ""},
                {"GET", R"(/openshift/details/(.*))", true, "continuum", "observe", ""},
                {"POST", "/openshift/clusters/request", false, "continuum", "control", "use"},
                {"GET", "/openstack/resources", false, "continuum", "observe", ""},
                {"GET", "/openstack/clusters", false, "continuum", "observe", ""},
                {"GET", R"(/openstack/details/(.*))", true, "continuum", "observe", ""},
                {"POST", "/openstack/clusters/request", false, "continuum", "control", "use"},
                {"GET", "/proxmox/resources", false, "continuum", "observe", ""},
                {"GET", "/proxmox/clusters", false, "continuum", "observe", ""},
                {"GET", R"(/proxmox/details/(.*))", true, "continuum", "observe", ""},
                {"POST", "/proxmox/clusters/request", false, "continuum", "control", "use"},

                // APIRoutes_GitHubActions.cpp
                {"GET", "/github/actions/workflow", false, "github_actions", "observe", ""},
                {"POST", "/github/actions/dispatch", false, "github_actions", "control", ""},
                {"GET", R"(/github/actions/tasks/([0-9a-fA-F-]{36}))", true, "github_actions", "observe", ""},
                {"GET", R"(/github/actions/runs/([0-9]{1,20}))", true, "github_actions", "observe", ""},
                {"POST", R"(/github/actions/runs/([0-9]{1,20})/cancel)", true, "github_actions", "control", ""},
                {"GET", R"(/github/actions/runs/([0-9]{1,20})/result)", true, "github_actions", "observe", ""},

                // APIRoutes_HostMaintenance.cpp: starting, aborting or resuming
                // maintenance drains Slurm, Kubernetes and host services and
                // can reboot a host.
                {"GET", "/hosts/maintenance", false, "continuum", "observe", ""},
                {"GET", "/hosts/maintenance/status", false, "continuum", "observe", ""},
                {"POST", "/hosts/maintenance/start", false, "continuum", "control", ""},
                {"POST", "/hosts/maintenance/abort", false, "continuum", "control", ""},
                {"POST", "/hosts/maintenance/resume", false, "continuum", "control", ""},
                // Allowlisted site playbooks run by the estate deploy runner.
                // Queueing a run (or reading its log) is a release action.
                {"GET", "/deploy/playbooks", false, "continuum", "observe", ""},
                {"GET", "/deploy/runs", false, "continuum", "observe", ""},
                {"POST", "/deploy/runs", false, "continuum", "control", ""},
                {"GET", R"(/deploy/runs/([0-9]{8}T[0-9]{6}Z-[0-9a-f]{8}))", true, "continuum", "observe", ""},
                {"GET", R"(/deploy/runs/([0-9]{8}T[0-9]{6}Z-[0-9a-f]{8})/log)", true, "continuum", "control", ""},

                // APIRoutes_Tracey.cpp: agents post heartbeats and assessment
                // reports with tracey:use; agent control needs control.
                {"POST", "/tracey/agents/heartbeat", false, "tracey", "use", ""},
                {"GET", "/tracey/agents", false, "tracey", "observe", ""},
                {"GET", "/tracey/analytics", false, "tracey", "observe", ""},
                {"GET", "/tracey/fleet", false, "tracey", "observe", ""},
                {"GET", "/tracey/adaptive", false, "tracey", "observe", ""},
                {"GET", "/tracey/cve/status", false, "tracey", "observe", ""},
                {"GET", "/tracey/assessment/fleet", false, "tracey", "observe", ""},
                {"GET", "/tracey/ai-lab", false, "tracey", "observe", ""},
                {"POST", "/tracey/ai-lab/report", false, "tracey", "control", ""},
                {"GET", "/tracey/racks", false, "tracey", "observe", ""},
                {"GET", R"(/tracey/racks/([^/]+))", true, "tracey", "observe", ""},
                {"GET", R"(/tracey/agents/(.*)/analysis)", true, "tracey", "observe", ""},
                {"GET", R"(/tracey/agents/([^/]+)/server)", true, "tracey", "observe", ""},
                {"GET", R"(/tracey/agents/([^/]+)/gpus/([^/]+)/telemetry)", true, "tracey", "observe", ""},
                {"GET", R"(/tracey/agents/(.*)/assessment/plan)", true, "tracey", "observe", ""},
                {"POST", R"(/tracey/agents/(.*)/assessment/report)", true, "tracey", "use", ""},
                {"GET", R"(/tracey/agents/(.*)/compromise)", true, "tracey", "observe", ""},
                {"POST", R"(/tracey/agents/(.*)/control)", true, "tracey", "control", ""},
                {"GET", R"(/tracey/agents/(.*)/deepdive)", true, "tracey", "observe", ""},
        };

        struct CompiledRegexRule {
            const Rule* rule;
            std::string literalPrefix; // cheap pre-check before the regex runs
            std::regex pattern;
        };

        struct Index {
            std::unordered_map<std::string, const Rule*> exact;
            std::vector<CompiledRegexRule> regexRules;
        };

        std::string exactKey(const std::string& method, const std::string& path) {
            return method + " " + path;
        }

        std::string literalPrefixOf(const std::string& pattern) {
            static const std::string kMeta = "()[]{}^$*+?.|\\";
            size_t start = (!pattern.empty() && pattern.front() == '^') ? 1 : 0;
            std::string prefix;
            for (size_t i = start; i < pattern.size(); ++i) {
                if (kMeta.find(pattern[i]) != std::string::npos) {
                    break;
                }
                prefix.push_back(pattern[i]);
            }
            // A quantifier applies to the character before it, so that
            // character is not a certain prefix.
            if (prefix.size() < pattern.size() - start) {
                const char next = pattern[start + prefix.size()];
                if ((next == '?' || next == '*' || next == '{') && !prefix.empty()) {
                    prefix.pop_back();
                }
            }
            return prefix;
        }

        const Index& index() {
            static const Index built = [] {
                Index idx;
                for (const Rule& rule : kRules) {
                    if (rule.regex) {
                        idx.regexRules.push_back({&rule, literalPrefixOf(rule.pattern), std::regex(rule.pattern)});
                    } else {
                        idx.exact.emplace(exactKey(rule.method, rule.pattern), &rule);
                    }
                }
                return idx;
            }();
            return built;
        }

        std::string upper(std::string value) {
            std::transform(value.begin(), value.end(), value.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return value;
        }

        Requirement fromRule(const Rule& rule) {
            return {rule.serviceKey, rule.accessLevel, rule.legacyAccessLevel, true, rule.pattern};
        }
    } // namespace

    const std::vector<Rule>& rules() {
        return kRules;
    }

    Requirement requirementFor(const std::string& method, const std::string& path) {
        std::string normalized = upper(method);
        if (normalized == "HEAD") {
            normalized = "GET";
        }
        const Index& idx = index();
        const auto exact = idx.exact.find(exactKey(normalized, path));
        if (exact != idx.exact.end()) {
            return fromRule(*exact->second);
        }
        for (const CompiledRegexRule& candidate : idx.regexRules) {
            if (normalized != candidate.rule->method || path.rfind(candidate.literalPrefix, 0) != 0) {
                continue;
            }
            if (std::regex_match(path, candidate.pattern)) {
                return fromRule(*candidate.rule);
            }
        }
        return {"continuum", normalized == "GET" ? "observe" : "control", "", false, ""};
    }

    bool warnOnlyFromValue(const char* raw) {
        if (raw == nullptr) {
            return false;
        }
        std::string value(raw);
        value.erase(0, value.find_first_not_of(" \t\r\n"));
        value.erase(value.find_last_not_of(" \t\r\n") + 1);
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value == "warn";
    }

    bool tightenedRoutesWarnOnly() {
        static const bool warnOnly = warnOnlyFromValue(std::getenv("NMC_AUTHZ_TIGHTENED_ROUTES"));
        return warnOnly;
    }

} // namespace NMC::Server::RouteAccess
