// K8sHandlers_VCluster_Lifecycle.cpp
// Phase 2: Lifecycle Management Handlers
// Pause, Resume, Backup, Restore, Upgrade operations

#include "K8sHandlers.h"
#include "../Models/VClusterConfig.h"
#include "Utils.h"

namespace NMC {
    namespace Server {

        // ============================================================================
        // PAUSE VCLUSTER
        // ============================================================================

        void K8sHandlers::handlePauseVCluster(const httplib::Request&, httplib::Response& res) {
            sendErrorResponse(res, 501, "Pausing a vcluster is not supported yet; nothing was changed.");
        }

        // ============================================================================
        // RESUME VCLUSTER
        // ============================================================================

        void K8sHandlers::handleResumeVCluster(const httplib::Request&, httplib::Response& res) {
            sendErrorResponse(res, 501, "Resuming a vcluster is not supported yet; nothing was changed.");
        }

        // ============================================================================
        // BACKUP VCLUSTER
        // ============================================================================

        void K8sHandlers::handleBackupVCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing vcluster identifier.");
                }

                auto json_body = nlohmann::json::parse(req.body);
                std::string backup_name = json_body.value("backup_name", id + "-backup-" + std::to_string(std::time(nullptr)));

                // Find vcluster and get its configuration
                std::string config_id;
                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    // Search for vcluster with matching ID to get config_id
                    // In production, this would query from a persistent store
                    for (const auto& [cfg_id, cfg] : vclusterConfigsRef) {
                        if (cfg.vcluster_name == id) {
                            config_id = cfg_id;
                            break;
                        }
                    }
                }

                if (config_id.empty()) {
                    return sendErrorResponse(res, 404, "VCluster configuration not found for '" + id + "'.");
                }

                // Get the VClusterConfig
                Models::VClusterConfig config;
                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    if (vclusterConfigsRef.find(config_id) == vclusterConfigsRef.end()) {
                        return sendErrorResponse(res, 404, "VCluster configuration not found.");
                    }
                    config = vclusterConfigsRef[config_id];
                }

                // Create backup ConfigMap with vcluster config and metadata
                nlohmann::json backupData = {
                    {"backup_name", backup_name},
                    {"vcluster_id", id},
                    {"vcluster_name", config.vcluster_name},
                    {"config_id", config_id},
                    {"config", config.toJson()},
                    {"backup_timestamp", std::time(nullptr)},
                    {"backup_version", "1.0"}
                };

                nlohmann::json configMapObj = {
                    {"apiVersion", "v1"},
                    {"kind", "ConfigMap"},
                    {"metadata", {
                        {"name", backup_name},
                        {"namespace", "vcluster-backups"},
                        {"labels", {
                            {"vcluster.nmc/backup", "true"},
                            {"vcluster.nmc/source-id", id}
                        }}
                    }},
                    {"data", {
                        {"backup.json", backupData.dump(2)}
                    }}
                };

                // Create the backup namespace if it does not exist (409: it does)
                const std::string backupNsBody = nlohmann::json{
                    {"apiVersion", "v1"},
                    {"kind", "Namespace"},
                    {"metadata", {{"name", "vcluster-backups"}}}
                }.dump();
                const auto backupNs = callGeneric("", "v1", "namespaces", [&](genericClient_t* client) {
                    return Generic_createResource(client, backupNsBody.c_str());
                });
                if (!backupNs.ok() && backupNs.status != 409) {
                    return sendErrorResponse(res, backupNs.errorStatus(),
                                             "VCluster '" + id + "' was not backed up. "
                                                     + backupNs.failure("Namespace 'vcluster-backups'", "created"));
                }

                // The backup exists only when the answer holds it as it was sent.
                const std::string configMapBody = configMapObj.dump();
                const auto stored = callGeneric("", "v1", "configmaps", [&](genericClient_t* client) {
                    return Generic_createNamespacedResource(client, "vcluster-backups", configMapBody.c_str());
                });
                if (!stored.returned("ConfigMap", backup_name)
                        || stored.body.value("data", nlohmann::json()) != configMapObj["data"]) {
                    return sendErrorResponse(res, stored.errorStatus(),
                                             stored.failure("VCluster '" + id + "'", "backed up as '" + backup_name + "'"));
                }

                // TODO: In production, also snapshot PVCs using VolumeSnapshot API

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "VCluster '" + id + "' backed up successfully as '" + backup_name + "'.";
                apiResponse.data = {
                    {"backup_name", backup_name},
                    {"vcluster_id", id},
                    {"timestamp", std::time(nullptr)},
                    {"location", "ConfigMap: vcluster-backups/" + backup_name}
                };
                sendJsonResponse(res, apiResponse);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        // ============================================================================
        // RESTORE VCLUSTER
        // ============================================================================

        void K8sHandlers::handleRestoreVCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                auto json_body = nlohmann::json::parse(req.body);
                std::string backup_name = json_body.value("backup_name", "");
                std::string new_name = json_body.value("new_name", "");

                if (backup_name.empty()) {
                    return sendErrorResponse(res, 400, "Missing required parameter: backup_name.");
                }

                // Retrieve backup ConfigMap
                genericClient_t *cmClient = getGenericClient("", "v1", "configmaps");
                if (!cmClient) {
                    return sendErrorResponse(res, 500, "Failed to create ConfigMap client.");
                }

                char *cm_read_str = Generic_readNamespacedResource(
                    cmClient,
                    (char*)"vcluster-backups",
                    (char*)backup_name.c_str()
                );

                if (!cm_read_str) {
                    genericClient_free(cmClient);
                    return sendErrorResponse(res, 404, "Backup '" + backup_name + "' not found.");
                }

                auto cm = nlohmann::json::parse(cm_read_str);
                free(cm_read_str);
                genericClient_free(cmClient);

                // Parse backup data
                std::string backup_json_str = cm["data"].value("backup.json", "{}");
                auto backup_data = nlohmann::json::parse(backup_json_str);

                // Extract config
                Models::VClusterConfig config = Models::VClusterConfig::fromJson(backup_data.value("config", nlohmann::json::object()));

                // Use new name if provided
                if (!new_name.empty()) {
                    config.vcluster_name = new_name;
                }

                // Generate new ID for restored vcluster
                config.id = Utils::generateUniqueId("vc");

                // Create the vcluster using the restored config
                nlohmann::json create_request = {
                    {"name", config.vcluster_name},
                    {"namespace", "vcluster-" + config.vcluster_name},
                    {"config", config.toJson()}
                };

                // Simulate create request
                httplib::Request create_req;
                create_req.body = create_request.dump();

                handleCreateVCluster(create_req, res);

                // If successful, add restore metadata to response
                if (res.status >= 200 && res.status < 300) {
                    try {
                        auto response_data = nlohmann::json::parse(res.body);
                        if (response_data.contains("data")) {
                            response_data["data"]["restored_from"] = backup_name;
                            response_data["data"]["restore_timestamp"] = std::time(nullptr);
                            response_data["message"] = "VCluster restored from backup '" + backup_name + "' as '" + config.vcluster_name + "'.";
                            res.body = response_data.dump();
                        }
                    } catch (...) {
                        // If parsing fails, leave response as-is
                    }
                }

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        // ============================================================================
        // UPGRADE VCLUSTER
        // ============================================================================

        void K8sHandlers::handleUpgradeVCluster(const httplib::Request&, httplib::Response& res) {
            sendErrorResponse(res, 501, "Upgrading a vcluster is not supported yet; nothing was changed.");
        }

    } // namespace Server
} // namespace NMC
