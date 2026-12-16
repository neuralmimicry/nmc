// APIRoutes_Deploy.cpp
// Release: run an allowlisted SwarmHPC site playbook through the estate's
// deploy runner (see DeployRuns.h and docs/DEPLOY.md). Reading the playbooks
// and runs needs continuum:observe; queueing a run and reading its log need
// continuum:control (RouteAccess.cpp).

#include "APIRoutes.h"
#include "DeployRuns.h"
#include "HostMaintenance.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <random>
#include <sys/stat.h>
#include <unistd.h>

namespace NMC::Server {

namespace {

std::string deployEnv(const char* name) {
    const char* value = std::getenv(name);
    if (!value) return {};
    std::string text(value);
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(start, end - start + 1);
}

int64_t deployEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// The allowlist decides what the runner may run as the estate, so it must be
// owned by root (or the server's user) and writable by no one else.
bool readDeployAllowlist(const std::string& path, std::string& content, std::string& error) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        error = "cannot open " + path;
        return false;
    }
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || (info.st_mode & 0022) != 0 || info.st_size > 256 * 1024
        || !HostMaintenance::trustedOwner(info.st_uid, ::geteuid())) {
        ::close(fd);
        error = path + " must be a regular file of at most 256 KiB, owned by root or the server's user, and not group- or world-writable";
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

void sendDeployResponse(httplib::Response& res, const DeployRuns::Response& response) {
    res.status = response.status;
    res.set_header("Cache-Control", "no-store");
    res.set_content(response.body.dump(2, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
}

} // namespace

void APIRoutes::initDeployRuns() {
    DeployRuns::Config config;
    std::string enabled = deployEnv("NMC_DEPLOY_ENABLED");
    std::transform(enabled.begin(), enabled.end(), enabled.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    config.enabled = enabled == "true";
    if (!deployEnv("NMC_DEPLOY_SPOOL_DIR").empty()) config.spoolDir = deployEnv("NMC_DEPLOY_SPOOL_DIR");
    if (!deployEnv("NMC_DEPLOY_PLAYBOOKS").empty()) config.allowlistPath = deployEnv("NMC_DEPLOY_PLAYBOOKS");

    if (config.enabled) {
        std::string content;
        std::string error;
        if (!readDeployAllowlist(config.allowlistPath, content, error)) {
            deployConfigError = error;
        } else {
            const nlohmann::json document = nlohmann::json::parse(content, nullptr, false);
            if (document.is_discarded()) {
                deployConfigError = config.allowlistPath + " is not valid JSON";
            } else if (!DeployRuns::parseAllowlist(document, config.playbooks, error)) {
                deployConfigError = config.allowlistPath + ": " + error;
            }
        }
        if (!deployConfigError.empty()) {
            std::cerr << "[ERROR] Deploy allowlist rejected; deploys are disabled: " << deployConfigError << std::endl;
            config.enabled = false;
            config.playbooks.clear();
        }
    }
    deployRuns = std::make_unique<DeployRuns::Queue>(std::move(config));
}

void APIRoutes::registerDeployRoutes(httplib::Server& svr, const APIRoutes::RouteGuard& guard) {
    svr.Get("/deploy/playbooks", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        if (!deployRuns) return sendErrorResponse(res, 503, "Deploys are unavailable.");
        DeployRuns::Response response = deployRuns->playbooks();
        response.body["data"]["config_error"] =
            deployConfigError.empty() ? nlohmann::json(nullptr) : nlohmann::json(deployConfigError);
        sendDeployResponse(res, response);
    });
    svr.Get("/deploy/runs", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        if (!deployRuns) return sendErrorResponse(res, 503, "Deploys are unavailable.");
        size_t limit = 20;
        const std::string requested = req.get_param_value("limit");
        if (!requested.empty()) {
            if (requested.size() > 3 || !std::all_of(requested.begin(), requested.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                return sendErrorResponse(res, 400, "limit must be a number from 1 to 200.");
            }
            limit = std::clamp<size_t>(static_cast<size_t>(std::stoul(requested)), 1, 200);
        }
        sendDeployResponse(res, deployRuns->runs(limit));
    });
    svr.Post("/deploy/runs", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        if (!deployRuns) return sendErrorResponse(res, 503, "Deploys are unavailable.");
        const nlohmann::json request = nlohmann::json::parse(req.body, nullptr, false);
        if (request.is_discarded()) return sendErrorResponse(res, 400, "Request body must be a JSON object.");
        // The request id ties the run to the authenticated request log line.
        std::string requester = "api from " + req.remote_addr;
        const std::string requestId = res.get_header_value("X-Request-ID");
        if (!requestId.empty() && requestId.size() <= 64) requester += " request " + requestId;
        std::random_device device;
        const DeployRuns::Response response =
            deployRuns->submit(request, requester, deployEpochMs(), static_cast<uint32_t>(device()));
        if (response.status == 202) {
            recordServerStateEvent("deploy", response.body["data"].value("id", std::string{}), "queued",
                                   deployEpochMs(),
                                   {{"playbook", response.body["data"].value("playbook", std::string{})},
                                    {"check", response.body["data"].value("check", true)},
                                    {"requested_by", requester}});
        }
        sendDeployResponse(res, response);
    });
    svr.Get(R"(/deploy/runs/([0-9]{8}T[0-9]{6}Z-[0-9a-f]{8}))", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        if (!deployRuns) return sendErrorResponse(res, 503, "Deploys are unavailable.");
        sendDeployResponse(res, deployRuns->run(req.matches[1].str()));
    });
    svr.Get(R"(/deploy/runs/([0-9]{8}T[0-9]{6}Z-[0-9a-f]{8})/log)", [this, guard](const httplib::Request& req, httplib::Response& res) {
        if (!guard(req, res)) return;
        if (!deployRuns) return sendErrorResponse(res, 503, "Deploys are unavailable.");
        sendDeployResponse(res, deployRuns->log(req.matches[1].str(), 64 * 1024));
    });
}

} // namespace NMC::Server
