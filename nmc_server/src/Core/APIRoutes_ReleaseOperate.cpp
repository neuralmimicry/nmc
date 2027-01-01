// APIRoutes_ReleaseOperate.cpp
// Release/operate route registration for Refiner runtime control, VM lifecycle, and node recruitment.

#include "APIRoutes.h"
#include "K8sHandlers.h"

#include <chrono>
#include <iostream>
#include <string>

namespace NMC::Server {

    void APIRoutes::recordRefinerScale(const std::string& actor, const std::string& requestId,
                                       const nlohmann::json& change) {
        // Kubernetes has made the change already, so a failure here is only logged.
        try {
            nlohmann::json event = change;
            event["actor"] = actor;
            if (!requestId.empty() && requestId.size() <= 64) {
                event["request_id"] = requestId;
            }
            // Both the log and the store get valid UTF-8 on one line.
            const std::string line = event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            std::cout << "[refiner-scale] " << line << std::endl;
            recordServerStateEvent(
                    "refiner_deployment",
                    change.value("namespace", std::string{}) + "/" + change.value("deployment", std::string{}),
                    "scaled",
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count(),
                    nlohmann::json::parse(line)
            );
        } catch (const std::exception& error) {
            std::cerr << "[WARN] Refiner scale event not recorded: " << error.what() << std::endl;
        }
    }

    void APIRoutes::registerReleaseOperateRoutes(httplib::Server& svr, const APIRoutes::RouteGuard& guard) {
        svr.Get("/providers/compute", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleProviderComputeStatus(req, res);
        });
        svr.Get("/providers/compute/instances", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleProviderComputeList(req, res);
        });
        svr.Post("/providers/compute/instances/create", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleProviderComputeCreate(req, res);
        });
        svr.Post("/providers/compute/instances/action", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleProviderComputeAction(req, res);
        });
        svr.Get(R"(/providers/compute/jobs/([0-9a-f]{32}))", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleProviderComputeJob(req, res);
        });

        svr.Get("/k8s/refiner/status", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleGetRefinerStatus(req, res);
        });
        svr.Get("/k8s/workload/logs", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleGetWorkloadLogs(req, res);
        });
        svr.Get("/k8s/deployment/status", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleGetDeploymentStatus(req, res);
        });
        svr.Get("/k8s/deployment/events", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleGetDeploymentEvents(req, res);
        });
        svr.Get("/k8s/statefulset/status", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleGetStatefulSetStatus(req, res);
        });
        svr.Post("/k8s/deployment/image-rollout", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleRolloutDeploymentImage(req, res);
        });
        svr.Post("/k8s/octobot/configuration", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleConfigureOctoBot(req, res);
        });
        svr.Post("/k8s/aarnn/fpv-storage", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            k8sHandlers->handleConfigureAarnnFpvStorage(req, res);
        });
        svr.Post("/k8s/refiner/scale", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            const std::string actor = requestActor(req);
            k8sHandlers->handleScaleRefiner(req, res, [&](const nlohmann::json& change) {
                recordRefinerScale(actor, res.get_header_value("X-Request-ID"), change);
            });
        });

        svr.Post("/vm/create", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleCreateVM(req, res);
        });
        svr.Delete(R"(/vm/delete/(.*))", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleDeleteVM(req, res);
        });
        svr.Get(R"(/vm/get/(.*))", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleGetVM(req, res);
        });
        svr.Get("/vm/list", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleListVMs(req, res);
        });
        svr.Get("/vm/list-locations", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleListVMLocations(req, res);
        });
        svr.Get("/vm/list-os", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleListVMOSImages(req, res);
        });
        svr.Get("/vm/list-sku", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleListVMSKUs(req, res);
        });
        svr.Post(R"(/vm/restart/(.*))", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleRestartVM(req, res);
        });
        svr.Post(R"(/vm/resume/(.*))", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleResumeVM(req, res);
        });
        svr.Post(R"(/vm/suspend/(.*))", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleSuspendVM(req, res);
        });

        svr.Post("/node/recruit", [this, guard](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return;
            handleRecruitNode(req, res);
        });
    }

} // namespace NMC::Server
