// APIRoutes_HostMaintenance.cpp
// Release/operate: planned host maintenance (drain, maintain, rejoin,
// rebalance). Reads need continuum:observe; start, abort and resume need
// continuum:control (see routeAccessRequirement in APIRoutes_ControlSurface.cpp).

#include "APIRoutes.h"
#include "DeviceManagement.h"
#include "HostMaintenance.h"
#include "HostMaintenanceAdapters.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

namespace NMC::Server {

namespace {

std::string envString(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string{};
}

std::string trimmed(const std::string& value) {
    const auto start = value.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    const auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(start, end - start + 1);
}

std::string lowered(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

int64_t epochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// The configuration names hosts, ssh identities and commands Continuum runs
// as root on the estate, so it must not be writable by anyone else.
bool readPrivateConfig(const std::string& path, std::string& content, std::string& error) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        error = "cannot open " + path;
        return false;
    }
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || (info.st_mode & 0022) != 0 || info.st_size > 1024 * 1024
        || !HostMaintenance::trustedOwner(info.st_uid, ::geteuid())) {
        ::close(fd);
        error = path + " must be a regular file of at most 1 MiB, owned by root or the server's user, and not group- or world-writable";
        return false;
    }
    content.resize(static_cast<size_t>(info.st_size));
    size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t count = ::read(fd, content.data() + offset, content.size() - offset);
        if (count <= 0) {
            ::close(fd);
            error = "cannot read " + path;
            return false;
        }
        offset += static_cast<size_t>(count);
    }
    ::close(fd);
    return true;
}

void sendEngineResponse(httplib::Response& res, int status, const nlohmann::json& body) {
    res.status = status;
    res.set_header("Cache-Control", "no-store");
    // Never throws on invalid UTF-8: a response must not fail after the
    // engine has already acted.
    res.set_content(HostMaintenance::safeDump(body, 2), "application/json");
}

struct Settings {
    HostMaintenance::Config config;
    HostMaintenance::AdapterConfig adapters;
    std::string error;  ///< Why the configuration file was rejected.
};

Settings readSettings() {
    using namespace HostMaintenance;
    Settings settings;
    Config& config = settings.config;
    config.enabled = lowered(trimmed(envString("NMC_HOST_MAINTENANCE_ENABLED"))) == "true";
    config.statePath = trimmed(envString("NMC_HOST_MAINTENANCE_STATE_PATH"));
    if (config.statePath.empty()) config.statePath = "/var/lib/nmc/host-maintenance-state.json";
    config.markerPath = trimmed(envString("NMC_HOST_MAINTENANCE_MARKER_PATH"));

    const std::string configPath = trimmed(envString("NMC_HOST_MAINTENANCE_CONFIG"));
    if (!configPath.empty()) {
        std::string content;
        std::string error;
        Config parsed = config;
        AdapterConfig parsedAdapters;
        if (!readPrivateConfig(configPath, content, error)) {
            settings.error = error;
        } else {
            const nlohmann::json document = nlohmann::json::parse(content, nullptr, false);
            if (document.is_discarded()) {
                settings.error = configPath + " is not valid JSON";
            } else if (!parseConfig(document, parsed, error) || !parseAdapterConfig(document, parsedAdapters, error)) {
                settings.error = configPath + ": " + error;
            } else {
                config = std::move(parsed);
                settings.adapters = std::move(parsedAdapters);
            }
        }
        if (!settings.error.empty()) {
            // An invalid policy never runs: no host is maintainable, but any
            // persisted open operation still holds its host's power actions,
            // and an unreadable state holds every device.
            config.enabled = false;
            config.hosts.clear();
            config.automation.enabled = false;
        }
    }
    return settings;
}

} // namespace

std::filesystem::path APIRoutes::hostMaintenanceStateFile() {
    return readSettings().config.statePath;
}

void APIRoutes::initHostMaintenance() {
    using namespace HostMaintenance;
    Settings settings = readSettings();
    Config config = std::move(settings.config);
    hostMaintenanceConfigError = settings.error;
    if (!hostMaintenanceConfigError.empty()) {
        std::cerr << "[ERROR] Host maintenance configuration rejected: " << hostMaintenanceConfigError << std::endl;
    }

    EstatePorts::Callbacks callbacks;
    callbacks.inventoryPresence = [this](const std::string& hostId) -> std::string {
        return deviceManagement ? deviceManagement->inventoryPresence(hostId) : std::string("no_inventory");
    };
    callbacks.aarnnInventory = [this](std::string& error) { return buildAarnnInventoryPayload("", "", error); };
    callbacks.traceyAgentHealthy = [this](const std::string& agentId) -> std::optional<bool> {
        std::lock_guard<std::mutex> lock(dataMutex);
        const auto it = traceyAgents.find(agentId);
        if (it == traceyAgents.end() || it->second.lastSeenEpochMs <= 0) return std::nullopt;
        // Unknown and stale both count against the host's peers: capacity
        // is only credited for hosts whose Tracey agent reported recently.
        const int64_t ageMs = epochMs() - it->second.lastSeenEpochMs;
        const bool fresh = ageMs >= 0 && ageMs <= std::max<int64_t>(5, traceyStaleAfterSeconds) * 1000;
        const std::string status = lowered(it->second.status);
        const bool healthy = status == "healthy" || status == "ok" || status == "ready" || status == "running";
        return healthy && !it->second.stale && fresh;
    };
    callbacks.emit = [this](const nlohmann::json& event) {
        // Round-trip through the replacing serialiser: the store and the log
        // only ever see valid UTF-8, and an event can never throw here.
        const std::string line = HostMaintenance::safeDump(event);
        std::cout << "[host-maintenance] " << line << std::endl;
        try {
            const nlohmann::json clean = nlohmann::json::parse(line, nullptr, false);
            if (clean.is_object()) {
                recordServerStateEvent("host_maintenance",
                                       clean.value("host_id", std::string{}),
                                       clean.value("type", std::string{"event"}),
                                       clean.value("ts_ms", int64_t{0}),
                                       clean);
            }
        } catch (const std::exception& exception) {
            std::cerr << "[WARN] Host maintenance event not stored: " << exception.what() << std::endl;
        }
    };
    hostMaintenancePorts = std::make_unique<EstatePorts>(settings.adapters, std::move(callbacks));
    if (hostMaintenanceConfigError.empty() && !config.hosts.empty()) {
        // The BMC guard matches maintenance hosts to inventory device ids: a
        // host id the inventory does not know would silently go unguarded.
        Engine probe(config, *hostMaintenancePorts);
        const std::vector<std::string> missing = probe.hostsMissingFromInventory();
        if (!missing.empty()) {
            std::string names;
            for (const auto& id : missing) names += (names.empty() ? "" : ", ") + id;
            hostMaintenanceConfigError = "host id(s) not in the device inventory: " + names
                                         + " (maintenance hosts must use the inventory's device ids)";
            std::cerr << "[ERROR] Host maintenance configuration rejected: " << hostMaintenanceConfigError << std::endl;
            config.enabled = false;
            config.hosts.clear();
            config.automation.enabled = false;
        }
    }
    hostMaintenance = std::make_unique<Engine>(config, *hostMaintenancePorts);
    std::string loadError;
    if (!hostMaintenance->load(loadError)) {
        std::cerr << "[ERROR] Host maintenance state unavailable (" << loadError
                  << "); power actions on configured hosts are held until it is repaired." << std::endl;
    }
    if (deviceManagement) {
        HostMaintenance::Engine* engine = hostMaintenance.get();
        deviceManagement->setPowerActionGate([engine](const std::string& deviceId, const std::vector<std::string>& managed) {
            return engine->powerActionBlocker(deviceId, managed);
        });
    }
    if (!hostMaintenanceConfigError.empty()) {
        // Do not advance persisted operations under a policy that failed to
        // load: they stay where they are and keep holding their hosts.
        std::cerr << "[WARN] Host maintenance worker not started; fix the configuration and restart." << std::endl;
        return;
    }
    hostMaintenance->startBackground();
}

void APIRoutes::registerHostMaintenanceRoutes(httplib::Server& svr, const APIRoutes::RouteGuard& guard) {
    svr.Get("/hosts/maintenance", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        handleHostMaintenanceList(req, res);
    });
    svr.Get("/hosts/maintenance/status", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        handleHostMaintenanceStatus(req, res);
    });
    svr.Post("/hosts/maintenance/start", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        handleHostMaintenanceMutation(req, res, "start");
    });
    svr.Post("/hosts/maintenance/abort", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        handleHostMaintenanceMutation(req, res, "abort");
    });
    svr.Post("/hosts/maintenance/resume", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        handleHostMaintenanceMutation(req, res, "resume");
    });
}

void APIRoutes::handleHostMaintenanceList(const httplib::Request&, httplib::Response& res) {
    if (!hostMaintenance) return sendErrorResponse(res, 503, "Host maintenance is unavailable.");
    nlohmann::json data = hostMaintenance->list();
    data["config_error"] = hostMaintenanceConfigError.empty() ? nlohmann::json(nullptr) : nlohmann::json(hostMaintenanceConfigError);
    sendEngineResponse(res, 200, {{"success", true}, {"message", "Host maintenance overview retrieved."}, {"data", data}});
}

void APIRoutes::handleHostMaintenanceStatus(const httplib::Request& req, httplib::Response& res) {
    if (!hostMaintenance) return sendErrorResponse(res, 503, "Host maintenance is unavailable.");
    const std::string hostId = trimmed(req.get_param_value("host_id"));
    if (hostId.empty()) return sendErrorResponse(res, 400, "host_id is required.");
    const auto response = hostMaintenance->status(hostId);
    sendEngineResponse(res, response.status, response.body);
}

void APIRoutes::handleHostMaintenanceMutation(const httplib::Request& req, httplib::Response& res, const std::string& operation) {
    if (!hostMaintenance) return sendErrorResponse(res, 503, "Host maintenance is unavailable.");
    const nlohmann::json request = nlohmann::json::parse(req.body, nullptr, false);
    if (request.is_discarded() || !request.is_object()) {
        return sendErrorResponse(res, 400, "Request body must be a JSON object.");
    }
    HostMaintenance::Engine::Response response;
    if (operation == "start") {
        // The request id ties the record to the authenticated request log line.
        std::string requester = "api from " + req.remote_addr;
        const std::string requestId = trimmed(res.get_header_value("X-Request-ID"));
        if (!requestId.empty() && requestId.size() <= 64) requester += " request " + requestId;
        response = hostMaintenance->start(request, requester);
    } else if (operation == "abort") {
        response = hostMaintenance->abort(request);
    } else {
        response = hostMaintenance->resume(request);
    }
    sendEngineResponse(res, response.status, response.body);
}

} // namespace NMC::Server
