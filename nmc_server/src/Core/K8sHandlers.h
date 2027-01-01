// src/Core/K8sHandlers.h
#pragma once

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <cstdint>
#include <vector>
#include <mutex>
#include <functional> // For std::function
#include <optional>   // For std::optional
#include <chrono>

#include "../Models/K8sCluster.h"
#include "../Models/CloudResponse.h"
#include "Utils.h" // For Utils::generateUniqueId

#ifdef __cplusplus
extern "C" {
#endif
// Include Kubernetes C client headers
#include <kubernetes/include/apiClient.h>
#include <kubernetes/include/generic.h> // For genericClient_t, Generic_create, genericClient_free
#include <kubernetes/include/keyValuePair.h> // Correct header for keyValuePair_t
#include <kubernetes/include/list.h>
#include <kubernetes/config/kube_config.h>
#include <kubernetes/api/CoreV1API.h>     // For CoreV1API_t, CoreV1API_create, CoreV1API_free
// Required for Kubernetes C client data structures
#include <kubernetes/model/v1_object_meta.h>
#include <kubernetes/model/v1_node.h>
#include <kubernetes/model/v1_node_list.h>
#include <kubernetes/model/v1_label_selector.h> // Potentially needed for labels
#ifdef __cplusplus
} // End of extern "C" block
#endif

namespace NMC {
    namespace Server {

        /**
         * @brief Holds the shared Kubernetes client for one handler and puts a
         * deadline on every call made while it is held (NMC-G03).
         *
         * The generated Kubernetes C client sets no CURLOPT_TIMEOUT and
         * libcurl's default connect timeout is 300 s, while every handler
         * serialises on apiClientMutex. One stalled API call therefore held
         * the mutex, and the HTTP workers queued behind it, for minutes. The
         * scope locks the mutex and installs a libcurl progress callback that
         * aborts any transfer once the deadline passes, so the mutex is held
         * for at most NMC_K8S_REQUEST_TIMEOUT_SECONDS (default 20) per
         * handler. Nested scopes on the same thread (the mutex is recursive)
         * keep the outer deadline.
         */
        class KubernetesCallScope {
        public:
            KubernetesCallScope(std::recursive_mutex& mutex, apiClient_t* client, int seconds);
            ~KubernetesCallScope();
            KubernetesCallScope(const KubernetesCallScope&) = delete;
            KubernetesCallScope& operator=(const KubernetesCallScope&) = delete;

        private:
            static int abortAfterDeadline(void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t);

            std::lock_guard<std::recursive_mutex> lock_;
            apiClient_t* client_{nullptr};
            decltype(apiClient_t::progress_func) previousFunc_{nullptr};
            void* previousData_{nullptr};
            bool installed_{false};
            std::chrono::steady_clock::time_point deadline_;
        };

        /**
         * @brief A class to encapsulate Kubernetes (K8s) API handler logic.
         *
         * This class manages the data for K8s clusters and provides
         * methods to handle API requests related to K8s operations by communicating
         * with a live Kubernetes API server using the official C client.
         */
        class K8sHandlers {
        public:
            /**
             * @brief Throws std::invalid_argument for a setting that must end
             * the start of the server.
             *
             * main() calls this before it starts anything, so that a refused
             * start has no threads to stop and writes no state.
             */
            static void checkSettings();

            /**
             * @brief Constructor for K8sHandlers.
             *
             * Initializes the K8sHandlers with Kubernetes API client configuration,
             * a mutex for thread safety.
             */
            K8sHandlers(
                    const std::string& api_server_url,
                    const std::string& kubeconfig_path,
                    std::mutex& mutex_ref,
                    std::vector<Models::K8sCluster>& k8s_clusters_ref,
                    std::unordered_map<std::string, Models::VClusterConfig>& vcluster_configs_ref,
                    std::function<void(httplib::Response&, const Models::CloudResponse&)> send_json_cb,
                    std::function<void(httplib::Response&, int, const std::string&)> send_error_cb,
                    std::function<void(int64_t)> state_snapshot_cb
            );

            ~K8sHandlers();

            // Handlers for K8s API operations
            void handleCreateK8sCluster(const httplib::Request& req, httplib::Response& res);
            void handleDeleteK8sCluster(const httplib::Request& req, httplib::Response& res);
            void handleGetK8sCluster(const httplib::Request& req, httplib::Response& res);
            void handleGetK8sClusterDetails(const httplib::Request& req, httplib::Response& res);
            void handleGetKubeConfig(const httplib::Request& req, httplib::Response& res);
            void handleListK8sClusters(const httplib::Request& req, httplib::Response& res);
            void handleListK8sLocations(const httplib::Request& req, httplib::Response& res);
            void handleK8sHealthCheck(const httplib::Request& req, httplib::Response& res);
            /** Read one node's capacity, allocatable resources and bounded Metrics API usage. */
            void handleGetNodeResources(const httplib::Request& req, httplib::Response& res);
            void handleGetDeploymentRecoveryStatus(const httplib::Request& req, httplib::Response& res);
            /** Read bounded Kubernetes Events for Pods selected by one Deployment. */
            void handleGetDeploymentEvents(const httplib::Request& req, httplib::Response& res);
            // Called with the target and the values before and after once
            // Kubernetes has accepted a change.
            using ChangeCallback = std::function<void(const nlohmann::json&)>;
            void handleRestartDeployment(const httplib::Request& req, httplib::Response& res,
                                         const ChangeCallback& onAccepted);
            void handleGetDeploymentStatus(const httplib::Request& req, httplib::Response& res);
            void handleGetStatefulSetStatus(const httplib::Request& req, httplib::Response& res);
            void handleRolloutDeploymentImage(const httplib::Request& req, httplib::Response& res,
                                              const ChangeCallback& onAccepted);
            void handleResumeK8sCluster(const httplib::Request& req, httplib::Response& res);
            void handleSuspendK8sCluster(const httplib::Request& req, httplib::Response& res);
            void handleGetRefinerStatus(const httplib::Request& req, httplib::Response& res);
            void handleGetWorkloadLogs(const httplib::Request& req, httplib::Response& res);
            void handleScaleRefiner(const httplib::Request& req, httplib::Response& res,
                                    const ChangeCallback& onAccepted);
            void handleConfigureOctoBot(const httplib::Request& req, httplib::Response& res,
                                        const ChangeCallback& onAccepted);
            void handleConfigureAarnnFpvStorage(const httplib::Request& req, httplib::Response& res,
                                                const ChangeCallback& onAccepted);

            // Vcluster management handlers
            void handleCreateVCluster(const httplib::Request& req, httplib::Response& res);
            void handleDeleteVCluster(const httplib::Request& req, httplib::Response& res);
            void handleGetVCluster(const httplib::Request& req, httplib::Response& res);
            void handleListVClusters(const httplib::Request& req, httplib::Response& res);
            void handleGetVClusterKubeConfig(const httplib::Request& req, httplib::Response& res);

            // Vcluster lifecycle handlers
            void handlePauseVCluster(const httplib::Request& req, httplib::Response& res);
            void handleResumeVCluster(const httplib::Request& req, httplib::Response& res);
            void handleBackupVCluster(const httplib::Request& req, httplib::Response& res);
            void handleRestoreVCluster(const httplib::Request& req, httplib::Response& res);
            void handleUpgradeVCluster(const httplib::Request& req, httplib::Response& res);

            // Vcluster configuration handlers
            void handleGetVClusterConfig(const httplib::Request& req, httplib::Response& res);
            void handleUpdateVClusterConfig(const httplib::Request& req, httplib::Response& res);

            // Vcluster monitoring handlers
            void handleGetVClusterMetrics(const httplib::Request& req, httplib::Response& res);
            void handleGetVClusterHealth(const httplib::Request& req, httplib::Response& res);
            void handleGetVClusterResources(const httplib::Request& req, httplib::Response& res);

            // Generic namespaced reads/lists used by higher-level API routes.
            std::optional<nlohmann::json> readNamespacedResource(const std::string& group,
                                                                 const std::string& version,
                                                                 const std::string& plural,
                                                                 const std::string& namespaceName,
                                                                 const std::string& resourceName);
            std::optional<nlohmann::json> listNamespacedResources(const std::string& group,
                                                                  const std::string& version,
                                                                  const std::string& plural,
                                                                  const std::string& namespaceName);

            /// Kubernetes DNS-1123 label: [a-z0-9]([-a-z0-9]*[a-z0-9])?, at most 63
            /// characters. Used to validate vcluster names, namespaces and path
            /// identifiers before they reach Kubernetes REST paths.
            static bool isDnsLabel(const std::string& value);

        private:
            std::optional<std::string> deploymentLabelSelector(const nlohmann::json& deployment) const;
            std::optional<nlohmann::json> listWorkloadPods(const std::string& namespaceName,
                                                           const std::string& labelSelector,
                                                           int limit,
                                                           long& responseStatus);

            // Kubernetes C client related members
            apiClient_t *apiClient;
            char *basePath;
            sslConfig_t *sslConfig;
            list_t *apiKeys; // List of apiKey_t for authentication
            // The generated Kubernetes C client stores mutable response state on
            // apiClient_t. Keep each request's API calls and response parsing
            // together; recursive use is needed by recovery helpers that call the
            // public namespaced-resource readers from inside a request handler.
            std::recursive_mutex apiClientMutex;
            /// Per-handler deadline for calls on apiClient (KubernetesCallScope).
            int kubernetesRequestTimeoutSeconds{20};
            // Workload logs use an isolated client because the generated C client
            // stores response state on apiClient_t and other routes are concurrent.
            apiClient_t *workloadLogsApiClient{nullptr};
            char *workloadLogsBasePath{nullptr};
            sslConfig_t *workloadLogsSslConfig{nullptr};
            list_t *workloadLogsApiKeys{nullptr};
            // The isolated generated client stores its HTTP response on the
            // apiClient_t. A recursive lock permits status/log handlers to
            // reuse the bounded PodList helper while holding one request-wide
            // critical section.
            std::recursive_mutex workloadLogsClientMutex;
            // Recovery is allowed only for the cluster identity explicitly
            // bound to this process's single active kubeconfig context.
            std::string activeRecoveryClusterId;
            // A separate explicit switch keeps production recovery disabled
            // until the operator enables it after validating the scope.
            bool recoveryEnabled{false};
            // Image changes use a separate explicit policy gate and allowlisted workload label.
            bool imageRolloutEnabled{false};
            // OctoBot runtime policy changes have their own opt-in gate and workload label.
            bool octobotConfigurationEnabled{false};
            // The one Deployment that the Refiner scale route may change, and
            // the highest number of copies it accepts.
            std::string refinerNamespace{"refiner"};
            std::string refinerDeployment{"refiner"};
            int refinerMaxReplicas{1};
            // The legacy direct-URL fallback intentionally lacks kubeconfig
            // credentials and must never be used for recovery writes.
            bool recoveryClientReady{false};

            // Internal helper to convert K8s JSON (from generic client) to Models::K8sCluster
            std::optional<Models::K8sCluster> parseKubernetesObjectToK8sCluster(const nlohmann::json& k8sObject);
            // Internal helper for generic client calls
            genericClient_t *getGenericClient(const std::string& group, const std::string& version, const std::string& plural);
            nlohmann::json inspectDeploymentRecoveryState(const std::string& namespaceName,
                                                          const std::string& deploymentName,
                                                          std::string& error);

            /// Result of one generic-client call. The generated client returns
            /// a body for every status except 401 (src/generic.c), so success
            /// must be judged from the HTTP status, never from a non-null
            /// pointer (NMC-G07).
            struct K8sCallResult {
                long status{0};
                nlohmann::json body;
                bool hasJsonBody{false};
                bool ok() const { return status >= 200 && status < 300; }
                /// True when Kubernetes accepted the call and answered with
                /// this object. Use it where the object itself is the proof.
                bool returned(const std::string& kind, const std::string& name) const;
                /// The error for the caller, as in "X was not deleted: Kubernetes
                /// refused it with status 403 (Forbidden)." Without a refusal
                /// (no answer, or an unexpected one) it says that the outcome is
                /// not known. It never repeats Kubernetes' free text.
                std::string failure(const std::string& subject, const std::string& participle) const;
                /// The status for the caller: the one from Kubernetes for a
                /// refusal, but 502 for no answer, for an unexpected one and
                /// for a 401, which concerns this server's own access.
                int errorStatus() const;
            };
            /// Runs @p call with a fresh generic client and frees both the
            /// client and the returned string on every path. Every call that
            /// creates, changes or deletes something goes through here; see
            /// tests/contracts/kubernetes_write_calls_contract_test.py.
            K8sCallResult callGeneric(const std::string& group,
                                      const std::string& version,
                                      const std::string& plural,
                                      const std::function<char*(genericClient_t*)>& call);
            /// Drops the last answer of the shared client. After a 401 the
            /// client keeps the body and would put it in front of the next
            /// answer; without an answer it keeps the status of the call before.
            void clearLastAnswer();
            /// A vcluster found by locateVCluster.
            struct LocatedVCluster {
                std::string namespaceName;
                nlohmann::json statefulSet;
            };
            /// Finds the NMC-managed vcluster StatefulSet named @p id. Only
            /// namespaces labelled vcluster.loft.sh/managed-by=nmc-server are
            /// considered, and a StatefulSet counts only when its read returns
            /// 200 and it carries the same label. Returns an HTTP status for
            /// the caller (200, 400 for an invalid id, 404, or 502 when the
            /// Kubernetes API fails) and sets @p error otherwise.
            int locateVCluster(const std::string& id, LocatedVCluster& out, std::string& error);

            // VCluster helper methods
            bool createServiceAccount(const std::string& ns, const std::string& name);
            bool createRBACResources(const std::string& ns, const std::string& sa_name, const std::vector<std::string>& roles);
            bool createPodDisruptionBudget(const std::string& ns, const std::string& name, int minAvailable, const std::map<std::string, std::string>& matchLabels);
            bool createIngress(const std::string& ns, const std::string& name, const Models::NetworkingConfig& netConfig);
            nlohmann::json buildVClusterStatefulSet(const std::string& name, const std::string& ns, const Models::VClusterConfig& config);
            nlohmann::json buildVClusterService(const std::string& name, const std::string& ns, const Models::NetworkingConfig& netConfig);
            std::string extractClusterIdentifierFromRequest(const httplib::Request& req);
            bool clusterMatchesFilter(const nlohmann::json& cluster, const std::string& filterName);

            std::mutex& dataMutex; /**< Reference to the mutex (still useful for general thread safety). */
            std::mutex recoveryMutex; /**< Serializes recovery preflights and conditional recovery writes. */
            std::mutex rolloutMutex; /**< Serializes rollout decisions and idempotency checks. */
            std::vector<Models::K8sCluster>& k8sClustersRef; /**< Reference to persisted K8s cluster registry */
            std::unordered_map<std::string, Models::VClusterConfig>& vclusterConfigsRef; /**< Reference to VCluster configs storage */

            // Callbacks for sending responses, provided by APIRoutes
            std::function<void(httplib::Response&, const Models::CloudResponse&)> sendJsonResponse;
            std::function<void(httplib::Response&, int, const std::string&)> sendErrorResponse;
            // Fire-and-forget callback used to debounce durable registry snapshots.
            std::function<void(int64_t)> scheduleStateSnapshot;

            // CRD Group, Version, Plural for our hypothetical K8sCluster
            const std::string K8S_CLUSTER_CRD_GROUP = "aarnn.network";
            const std::string K8S_CLUSTER_CRD_VERSION = "v1";
            const std::string K8S_CLUSTER_CRD_PLURAL = "k8sclusters";
        };

    } // namespace Server
} // namespace NMC
