// Unit tests for RouteAccess, the explicit route -> service_access table (G5).
//
// Before G5 an unlisted write needed only continuum:use. These checks read
// every route registration from the server sources and fail when:
//   - a route, or a whole route group, is registered twice (httplib keeps the
//     first, the copy is dead);
//   - a registered route has no rule in RouteAccess.cpp;
//   - a rule asks for less than the route needed before G5, or raises a
//     route without recording the old level for the warn phase;
//   - a rule is neither a registration nor a refinement of a registered regex.

#include "../../nmc_server/src/Core/RouteAccess.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifndef NMC_ROUTE_SOURCE_DIR
#error "NMC_ROUTE_SOURCE_DIR must point at nmc_server/src/Core"
#endif

namespace {
    using NMC::Server::RouteAccess::Requirement;
    using NMC::Server::RouteAccess::Rule;
    using NMC::Server::RouteAccess::requirementFor;
    using NMC::Server::RouteAccess::rules;
    using NMC::Server::RouteAccess::warnOnlyFromValue;

    int failures = 0;

    void check(bool condition, const std::string& name) {
        if (!condition) {
            std::cout << "FAIL " << name << "\n";
            ++failures;
        }
    }

    void checkVerbose(bool condition, const std::string& name) {
        std::cout << (condition ? "ok   " : "FAIL ") << name << "\n";
        if (!condition) {
            ++failures;
        }
    }

    struct Registration {
        std::string file;
        std::string method;
        std::string pattern;
        bool regex = false;
    };

    std::string upper(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return value;
    }

    struct RouteSources {
        std::vector<Registration> registrations;
        std::map<std::string, int> registerCalls; // registerXRoutes(svr, guard) call sites
    };

    RouteSources readRouteSources() {
        namespace fs = std::filesystem;
        std::vector<fs::path> files;
        for (const auto& entry : fs::directory_iterator(NMC_ROUTE_SOURCE_DIR)) {
            const std::string name = entry.path().filename().string();
            const std::string ext = entry.path().extension().string();
            if (name.rfind("APIRoutes", 0) == 0 && (ext == ".cpp" || ext == ".inl")) {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());

        const std::regex registration(
                R"re(svr\.(Get|Post|Put|Delete|Patch)\(\s*(?:R"\((.*?)\)"|"([^"]+)"))re");
        const std::regex registerCall(R"re(\b(register[A-Za-z]+Routes)\(\s*svr\s*,\s*guard\s*\);)re");
        RouteSources found;
        for (const auto& path : files) {
            std::ifstream in(path);
            std::stringstream buffer;
            buffer << in.rdbuf();
            const std::string source = buffer.str();
            for (auto it = std::sregex_iterator(source.begin(), source.end(), registration);
                 it != std::sregex_iterator(); ++it) {
                const std::smatch& m = *it;
                Registration reg;
                reg.file = path.filename().string();
                reg.method = upper(m[1].str());
                reg.regex = m[2].matched;
                reg.pattern = reg.regex ? m[2].str() : m[3].str();
                found.registrations.push_back(reg);
            }
            for (auto it = std::sregex_iterator(source.begin(), source.end(), registerCall);
                 it != std::sregex_iterator(); ++it) {
                ++found.registerCalls[(*it)[1].str()];
            }
        }
        return found;
    }

    void replaceAll(std::string& value, const std::string& from, const std::string& to) {
        size_t pos = 0;
        while ((pos = value.find(from, pos)) != std::string::npos) {
            value.replace(pos, from.size(), to);
            pos += to.size();
        }
    }

    // A concrete path that the registered pattern matches.
    std::string samplePath(const std::string& pattern) {
        static const std::vector<std::pair<std::string, std::string>> substitutions = {
                {"([0-9]{8}T[0-9]{6}Z-[0-9a-f]{8})", "20261216T093000Z-1a2b3c4d"},
                {"([0-9a-fA-F-]{36})", "123e4567-e89b-12d3-a456-426614174000"},
                {"([0-9a-f]{32})", "0123456789abcdef0123456789abcdef"},
                {"([0-9]{1,20})", "42"},
                {"([^/]+)", "x"},
                {"(.*)", "x"},
                {"([A-Za-z0-9._-]+)", "x.png"},
                {R"((dashboard\.css|dashboard\.js|service-access\.js|auth\.js|style\.css))", "dashboard.css"},
                {R"(\.)", "."},
                {"/?$", ""},
                {"^", ""},
                {"$", ""},
        };
        std::string sample = pattern;
        for (const auto& [from, to] : substitutions) {
            replaceAll(sample, from, to);
        }
        return sample;
    }

    int rank(const std::string& level) {
        if (level == "observe") return 1;
        if (level == "use") return 2;
        if (level == "control") return 3;
        return 0;
    }

    // routeAccessRequirement as it stood before G5, kept to prove that the
    // table never asks for less than the old chain did.
    std::pair<std::string, std::string> legacyRequirement(const std::string& method, const std::string& path) {
        if (path == "/auth/session" || path == "/auth/session/"
            || path == "/services/health/monitoring/auth/session"
            || path == "/services/health/monitoring/auth/session/") {
            return {"", ""};
        }
        if (path.rfind("/tracey/", 0) == 0) {
            if (method == "POST") {
                if (path == "/tracey/agents/heartbeat" || path.find("/assessment/report") != std::string::npos) {
                    return {"tracey", "use"};
                }
                return {"tracey", "control"};
            }
            return {"tracey", "observe"};
        }
        if (path.rfind("/gail/trading/", 0) == 0) {
            return {"gail_trading", method == "GET" ? "observe" : "control"};
        }
        if (path.rfind("/aarnn/", 0) == 0) {
            if (path == "/aarnn/proxy/runtime") return {"aarnn", "use"};
            if (path == "/aarnn/proxy/control") return {"aarnn", "control"};
            if (method == "GET" && (path == "/aarnn/endpoints" || path == "/aarnn/inventory"
                                    || path == "/aarnn/runtime/resources")) {
                return {"aarnn", "observe"};
            }
            return {"aarnn", "control"};
        }
        if (path.rfind("/vcluster/", 0) == 0) {
            if (method != "GET" || path.rfind("/vcluster/get-config/", 0) == 0) return {"continuum", "control"};
            return {"continuum", "observe"};
        }
        if (path == "/hosts/maintenance" || path.rfind("/hosts/maintenance/", 0) == 0) {
            return {"continuum", method == "GET" ? "observe" : "control"};
        }
        // Born after G5 at these levels: a deploy run is a release action, and
        // its log may echo estate detail.
        if (path.rfind("/deploy/", 0) == 0) {
            const bool log = path.size() > 4 && path.compare(path.size() - 4, 4, "/log") == 0;
            return {"continuum", (method == "GET" && !log) ? "observe" : "control"};
        }
        if (path.rfind("/github/actions/", 0) == 0) {
            return {"github_actions", method == "GET" ? "observe" : "control"};
        }
        static const std::set<std::string> control = {
                "/node/recruit", "/k8s/refiner/scale", "/k8s/workload/logs", "/k8s/deployment/image-rollout",
                "/k8s/octobot/configuration", "/k8s/aarnn/fpv-storage", "/k8s/deployment/restart",
                "/devices/controllers/event-subscriptions", "/devices/controllers/actions",
                "/providers/compute/instances/create", "/providers/compute/instances/action"};
        if (path.rfind("/connections", 0) == 0 || control.count(path) > 0) {
            return {"continuum", "control"};
        }
        if (method == "GET") {
            return {"continuum", "observe"};
        }
        return {"continuum", "use"};
    }

    // Routes whose handlers never call the guard, plus /auth/session, which
    // authenticates but needs no service claim.
    const std::set<std::pair<std::string, std::string>> kNoServiceClaim = {
            {"GET", "/"},
            {"GET", "/index.html"},
            {"GET", "/docs"},
            {"GET", "/login"},
            {"POST", "/auth/login"},
            {"GET", "/auth/session"},
            {"GET", R"(^/services/health/monitoring/?$)"},
            {"GET", R"(^/services/health/monitoring/index\.html$)"},
            {"GET", R"(^/services/health/monitoring/login/?$)"},
            {"GET", R"(^/services/health/monitoring/(dashboard\.css|dashboard\.js|service-access\.js|auth\.js|style\.css)$)"},
            {"GET", R"(^/services/health/monitoring/public/([A-Za-z0-9._-]+)$)"},
            {"POST", R"(^/services/health/monitoring/auth/login/?$)"},
            {"GET", R"(^/services/health/monitoring/auth/session/?$)"},
            {"GET", "/logout"},
            {"GET", "/health"},
    };

    void expect(const std::string& method, const std::string& path, const std::string& service,
                const std::string& level, const std::string& legacy, bool mapped, const std::string& name) {
        const Requirement r = requirementFor(method, path);
        const bool ok = r.serviceKey == service && r.accessLevel == level && r.legacyAccessLevel == legacy
                        && r.mapped == mapped;
        checkVerbose(ok, name);
        if (!ok) {
            std::cout << "     got " << (r.serviceKey.empty() ? "<none>" : r.serviceKey) << ":" << r.accessLevel
                      << " legacy=" << r.legacyAccessLevel << " mapped=" << r.mapped << "\n";
        }
    }
} // namespace

int main() {
    const RouteSources sources = readRouteSources();
    const std::vector<Registration>& registrations = sources.registrations;
    checkVerbose(registrations.size() >= 150, "route registrations were found in the sources ("
                                               + std::to_string(registrations.size()) + ")");

    // 0. Each route group is registered from one call site only (the
    //    release/operate group used to be registered twice).
    bool groupsOnce = !sources.registerCalls.empty();
    for (const auto& [name, count] : sources.registerCalls) {
        if (count != 1) {
            groupsOnce = false;
            std::cout << "     " << name << " is called " << count << " times\n";
        }
    }
    checkVerbose(groupsOnce, "every route group is registered from one call site ("
                             + std::to_string(sources.registerCalls.size()) + " groups)");

    // 1. No route is registered twice.
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> seen;
    for (const auto& reg : registrations) {
        seen[{reg.method, reg.pattern}].push_back(reg.file);
    }
    int duplicates = 0;
    for (const auto& [key, files] : seen) {
        if (files.size() > 1) {
            ++duplicates;
            std::cout << "     duplicate " << key.first << " " << key.second << " in";
            for (const auto& f : files) std::cout << " " << f;
            std::cout << "\n";
        }
    }
    checkVerbose(duplicates == 0, "every route is registered once");

    // 2. Every registration has a rule with the same method, pattern and kind.
    std::map<std::pair<std::string, std::string>, const Rule*> ruleByKey;
    for (const Rule& rule : rules()) {
        const bool inserted = ruleByKey.emplace(std::make_pair(std::string(rule.method), std::string(rule.pattern)),
                                                &rule).second;
        check(inserted, std::string("rule listed once: ") + rule.method + " " + rule.pattern);
    }
    int unmapped = 0;
    for (const auto& [key, files] : seen) {
        const auto it = ruleByKey.find(key);
        if (it == ruleByKey.end()) {
            ++unmapped;
            std::cout << "     no RouteAccess rule for " << key.first << " " << key.second << " (" << files.front()
                      << ")\n";
            continue;
        }
        const bool registeredAsRegex = std::any_of(registrations.begin(), registrations.end(), [&](const auto& r) {
            return r.method == key.first && r.pattern == key.second && r.regex;
        });
        check(it->second->regex == registeredAsRegex, "rule kind matches the registration: " + key.second);
    }
    checkVerbose(unmapped == 0, "every registered route has an explicit rule");

    // 3. Each rule is a registration or refines a registered regex route.
    int stray = 0;
    for (const Rule& rule : rules()) {
        if (seen.count({rule.method, rule.pattern}) > 0) {
            continue;
        }
        const bool refines = !rule.regex && std::any_of(registrations.begin(), registrations.end(), [&](const auto& r) {
            return r.regex && r.method == rule.method && std::regex_match(std::string(rule.pattern), std::regex(r.pattern));
        });
        if (!refines) {
            ++stray;
            std::cout << "     rule matches no registered route: " << rule.method << " " << rule.pattern << "\n";
        }
    }
    checkVerbose(stray == 0, "every rule belongs to a registered route");

    // 4. Nothing is looser than before G5, and every raise records the old
    //    level for the warn phase.
    int regressions = 0;
    for (const auto& [key, files] : seen) {
        const std::string& method = key.first;
        const std::string sample = samplePath(key.second);
        const bool registeredAsRegex = ruleByKey.count(key) > 0 && ruleByKey.at(key)->regex;
        if (registeredAsRegex && !std::regex_match(sample, std::regex(key.second))) {
            ++regressions;
            std::cout << "     add a samplePath substitution for " << key.second << " (got " << sample << ")\n";
            continue;
        }
        const Requirement now = requirementFor(method, sample);
        const auto [legacyService, legacyLevel] = legacyRequirement(method, sample);
        if (now.serviceKey.empty()) {
            if (kNoServiceClaim.count(key) == 0) {
                ++regressions;
                std::cout << "     " << method << " " << key.second << " has no service claim\n";
            }
            continue;
        }
        if (!now.mapped) {
            ++regressions;
            std::cout << "     " << method << " " << key.second << " has no rule\n";
            continue;
        }
        if (now.serviceKey != legacyService || rank(now.accessLevel) < rank(legacyLevel)) {
            ++regressions;
            std::cout << "     " << method << " " << key.second << ": " << now.serviceKey << ":" << now.accessLevel
                      << " is looser than or differs from " << legacyService << ":" << legacyLevel << "\n";
            continue;
        }
        const bool raised = rank(now.accessLevel) > rank(legacyLevel);
        const std::string expectedLegacy = raised ? legacyLevel : "";
        if (now.legacyAccessLevel != expectedLegacy) {
            ++regressions;
            std::cout << "     " << method << " " << key.second << ": legacy level is '" << now.legacyAccessLevel
                      << "', expected '" << expectedLegacy << "'\n";
        }
    }
    checkVerbose(regressions == 0, "no route is looser than before G5 and every raise records its old level");

    // 5. The raised routes and the defaults.
    expect("POST", "/vm/create", "continuum", "control", "use", true, "VM create needs continuum:control");
    expect("DELETE", "/vm/delete/vm-1", "continuum", "control", "use", true, "VM delete needs continuum:control");
    expect("POST", "/vm/suspend/vm-1", "continuum", "control", "use", true, "VM suspend needs continuum:control");
    expect("POST", "/k8s/create", "continuum", "control", "use", true, "cluster create needs continuum:control");
    expect("DELETE", "/k8s/delete/c1", "continuum", "control", "use", true, "cluster delete needs continuum:control");
    expect("GET", "/k8s/get-config/c1", "continuum", "control", "observe", true,
           "a cluster kubeconfig needs continuum:control");
    expect("DELETE", "/bucket/delete/b1", "continuum", "control", "use", true, "bucket delete needs continuum:control");
    expect("POST", "/bucket/reset-key/b1", "continuum", "control", "use", true,
           "bucket key reset needs continuum:control");
    expect("POST", "/ssh/create", "continuum", "control", "use", true, "SSH key create needs continuum:control");
    expect("DELETE", "/ssh/delete/k1", "continuum", "control", "use", true, "SSH key delete needs continuum:control");
    expect("POST", "/model/upload", "continuum", "control", "use", true, "model upload needs continuum:control");
    expect("POST", "/proxmox/clusters/request", "continuum", "control", "use", true,
           "provider cluster requests need continuum:control");
    expect("GET", "/k8s/list", "continuum", "observe", "", true, "read views stay continuum:observe");
    expect("head", "/k8s/list", "continuum", "observe", "", true, "HEAD needs what GET needs");
    expect("GET", "/connections", "continuum", "control", "", true, "connections stay continuum:control");
    expect("POST", "/aarnn/proxy/runtime", "aarnn", "use", "", true, "AARNN runtime plane stays aarnn:use");
    expect("POST", "/aarnn/proxy/control", "aarnn", "control", "", true, "AARNN control plane stays aarnn:control");
    expect("POST", "/aarnn/proxy/other", "aarnn", "control", "", true, "other AARNN planes need aarnn:control");
    expect("POST", "/tracey/agents/heartbeat", "tracey", "use", "", true, "Tracey heartbeats stay tracey:use");
    expect("POST", "/tracey/agents/a1/assessment/report", "tracey", "use", "", true,
           "Tracey assessment reports stay tracey:use");
    expect("POST", "/tracey/agents/a1/control", "tracey", "control", "", true, "Tracey agent control stays control");
    expect("POST", "/gail/trading/pause", "gail_trading", "control", "", true, "trading pause stays control");
    expect("GET", "/auth/session", "", "", "", true, "/auth/session needs no service claim");
    expect("GET", "/services/health/monitoring/auth/session/", "", "", "", true,
           "the monitoring session route needs no service claim");
    expect("POST", "/hosts/maintenance/start", "continuum", "control", "", true, "maintenance start stays control");
    expect("POST", "/deploy/runs", "continuum", "control", "", true, "queueing a deploy run needs control");
    expect("GET", "/deploy/runs/20261216T093000Z-1a2b3c4d/log", "continuum", "control", "", true,
           "a deploy log needs control");
    expect("GET", "/deploy/runs/20261216T093000Z-1a2b3c4d", "continuum", "observe", "", true,
           "a deploy run's status is observable");
    expect("GET", "/not/a/route", "continuum", "observe", "", false, "an unmapped read defaults to observe");
    expect("POST", "/not/a/route", "continuum", "control", "", false, "an unmapped write defaults to control");
    expect("DELETE", "/not/a/route", "continuum", "control", "", false, "an unmapped delete defaults to control");
    expect("PATCH", "/vm/create", "continuum", "control", "", false, "a method without a rule defaults to control");
    expect("GET", "/k8s/list/", "continuum", "observe", "", false, "exact routes do not match a trailing slash");

    // 6. The warn-phase switch.
    checkVerbose(!warnOnlyFromValue(nullptr), "unset NMC_AUTHZ_TIGHTENED_ROUTES enforces");
    checkVerbose(!warnOnlyFromValue("enforce"), "enforce enforces");
    checkVerbose(!warnOnlyFromValue("warning"), "an unknown value enforces");
    checkVerbose(warnOnlyFromValue(" WARN \n"), "warn (any case, trimmed) lets legacy callers through");

    std::cout << (failures == 0 ? "all route access checks passed" : "route access checks failed") << "\n";
    return failures == 0 ? 0 : 1;
}
