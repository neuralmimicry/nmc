#ifndef NMC_CORE_CLOUD_API_CLIENT_H
#define NMC_CORE_CLOUD_API_CLIENT_H

#include <string>
#include <vector>
#include <map>
#include <memory>
#include <httplib.h>
#include "Models/Bucket.h"
#include "Models/K8sCluster.h"
#include "Models/SSHKey.h"
#include "Models/VM.h"
#include "Models/CloudResponse.h"
#include "Models/Connection.h"
#include <optional>
#include <nlohmann/json.hpp>

namespace httplib {
    class Client;
}

namespace NMC::Core {

    struct TraceySimulationQuery {
        int simulationNodes{-1};
        int simulationGpus{-1};
        int simulationCores{-1};
        std::string simulationStrategy;

        [[nodiscard]] bool hasAny() const {
            return simulationNodes > 0 || simulationGpus > 0 || simulationCores > 0 || !simulationStrategy.empty();
        }
    };

    /**
     * HTTP transport facade used by all CLI commands.
     *
     * Responsibilities:
     * - map command operations to concrete server routes
     * - normalize HTTP responses into `Models::CloudResponse`
     * - persist and resolve local connection profiles
     * - apply bearer auth headers with deterministic precedence
     */
    class CloudAPIClient {
    public:
        /**
         * Construct a client with a default fallback endpoint and local config path.
         *
         * If a default saved connection exists in the config, that endpoint overrides
         * the fallback host/port for this process.
         */
        CloudAPIClient(const std::string& host, int port, const std::string& configFilePath);
        ~CloudAPIClient();

        /** Declared platform identities; does not imply runtime or model qualification. */
        Models::CloudResponse getPlatformProducts();

        // Bucket Operations
        Models::CloudResponse createBucket(const std::string& name, const std::string& location, const std::string& type);
        Models::CloudResponse deleteBucket(const std::string& name);
        Models::CloudResponse getBucket(const std::string& name);
        Models::CloudResponse listBuckets(const std::string& filterName = "");
        Models::CloudResponse listBucketLocations();
        Models::CloudResponse listBucketTypes();
        Models::CloudResponse resetBucketKey(const std::string& name);

        // K8s Operations
        Models::CloudResponse createK8sCluster(const std::string& name, const std::string& region);
        Models::CloudResponse deleteK8sCluster(const std::string& id);
        Models::CloudResponse getK8sCluster(const std::string& id);
        Models::CloudResponse getKubeConfig(const std::string& id);
        Models::CloudResponse listK8sClusters(const std::string& filterName = "");
        Models::CloudResponse listK8sLocations(const std::string& filterSku = "");
        Models::CloudResponse getK8sHealth();
        /** Read one node's capacity and live Metrics API usage through Continuum. */
        Models::CloudResponse getK8sNodeResources(const std::string& nodeName);
        /** Read bounded logs from pods selected by an existing Deployment in the configured cluster. */
        Models::CloudResponse getK8sWorkloadLogs(const std::string& namespaceName,
                                                 const std::string& deploymentName,
                                                 int sinceSeconds = 300,
                                                 int tailLines = 500,
                                                 bool previous = false,
                                                 const std::string& containerName = {},
                                                 bool initContainer = false);
        Models::CloudResponse getRefinerDeploymentStatus(const std::string& namespaceName = "refiner",
                                                         const std::string& deploymentName = "refiner");
        Models::CloudResponse scaleRefinerDeployment(int replicas,
                                                     const std::string& namespaceName = "refiner",
                                                     const std::string& deploymentName = "refiner");
        /** Submit one validated Deployment recovery request with a stable idempotency key. */
        Models::CloudResponse restartDeployment(const std::string& clusterId,
                                                const std::string& namespaceName,
                                                const std::string& deploymentName,
                                                const std::string& requestId);
        /** Read live Deployment, Pod and host eligibility for a bounded recovery action. */
        Models::CloudResponse getDeploymentRecoveryStatus(const std::string& clusterId,
                                                          const std::string& namespaceName,
                                                          const std::string& deploymentName);
        /** Read bounded Deployment generation, replica readiness and container image status. */
        Models::CloudResponse getK8sDeploymentStatus(const std::string& clusterId,
                                                     const std::string& namespaceName,
                                                     const std::string& deploymentName);
        /** Read bounded Kubernetes Events for Pods selected by a Deployment. */
        Models::CloudResponse getK8sDeploymentEvents(const std::string& clusterId,
                                                      const std::string& namespaceName,
                                                      const std::string& deploymentName,
                                                      int maxEvents = 20);
        /** Read bounded StatefulSet readiness and its selected Pods through Continuum. */
        Models::CloudResponse getK8sStatefulSetStatus(const std::string& clusterId,
                                                      const std::string& namespaceName,
                                                      const std::string& statefulSetName);
        /** Request one compare-and-swap rollout to an immutable NeuralMimicry GHCR image digest. */
        Models::CloudResponse rolloutK8sDeploymentImage(const std::string& clusterId,
                                                        const std::string& namespaceName,
                                                        const std::string& deploymentName,
                                                        const std::string& containerName,
                                                        const std::string& image,
                                                        const std::string& expectedImage,
                                                        const std::string& requestId,
                                                        const std::string& changeId);
        /** Reconcile the allowlisted OctoBot runtime policy through Continuum.
         */
        Models::CloudResponse configureOctoBot(const std::string &clusterId,
                                               const std::string &requestId,
                                               const std::string &expectedRequestId,
                                               const std::string &changeId,
                                               bool liveExecution,
                                               bool serviceIntegrationsEnabled);
        Models::CloudResponse getDeviceInventory();
        Models::CloudResponse getRecoveryHistory();
        Models::CloudResponse configureAarnnFpvStorage(const std::string& clusterId,
            const std::string& deployment, const std::string& expectedImage, const std::string& image,
            const std::string& requestId, const std::string& changeId);
        Models::CloudResponse getDhcpObservations();
        Models::CloudResponse getHomeAssistantDevices();
        /** Reconcile allowlisted Home Assistant states against exact inventory device mappings. */
        Models::CloudResponse getHomeAssistantReconciliation();
        Models::CloudResponse getControllerDiagnostics(const std::string& controllerId);
        Models::CloudResponse configureControllerEventSubscription(const nlohmann::json& request);
        Models::CloudResponse executeControllerAction(const nlohmann::json& request);
        // Planned host maintenance (docs/HOST_MAINTENANCE.md).
        Models::CloudResponse listHostMaintenance();
        Models::CloudResponse getHostMaintenanceStatus(const std::string& hostId);
        Models::CloudResponse startHostMaintenance(const nlohmann::json& request);
        Models::CloudResponse abortHostMaintenance(const nlohmann::json& request);
        Models::CloudResponse resumeHostMaintenance(const nlohmann::json& request);
        Models::CloudResponse resumeK8sCluster(const std::string& id);
        Models::CloudResponse suspendK8sCluster(const std::string& id);

        // VCluster Operations
        Models::CloudResponse createVCluster(
            const std::string& name,
            const std::string& vclusterNamespace = "",
            const nlohmann::json& advancedConfig = nlohmann::json::object());
        Models::CloudResponse deleteVCluster(const std::string& id);
        Models::CloudResponse getVCluster(const std::string& id);
        Models::CloudResponse listVClusters(const std::string& filterName = "");
        Models::CloudResponse getVClusterKubeConfig(const std::string& id);

        // VCluster Lifecycle Operations
        Models::CloudResponse pauseVCluster(const std::string& id);
        Models::CloudResponse resumeVCluster(const std::string& id);
        Models::CloudResponse backupVCluster(const std::string& id, const std::string& backupName = "");
        Models::CloudResponse restoreVCluster(const std::string& backupName, const std::string& targetName = "");
        Models::CloudResponse upgradeVCluster(const std::string& id, const std::string& newVersion);

        // VCluster Configuration Operations
        Models::CloudResponse getVClusterConfig(const std::string& id);
        Models::CloudResponse updateVClusterConfig(const std::string& id, const nlohmann::json& config);

        // VCluster Monitoring Operations
        Models::CloudResponse getVClusterMetrics(const std::string& id);
        Models::CloudResponse getVClusterHealth(const std::string& id);
        Models::CloudResponse getVClusterResources(const std::string& id);

        // Model Operations
        Models::CloudResponse uploadModel(const std::string& filePath, const std::string& sku, const std::string& registryName, const std::string& tag);

        // SSH Key Operations
        Models::CloudResponse createSSHKey(const std::string& name, const std::string& publicKey, const std::string& description);
        Models::CloudResponse deleteSSHKey(const std::string& id);
        Models::CloudResponse listSSHKeys(const std::string& filterName = "");
        Models::CloudResponse getSSHKey(const std::string& id);

        // VM Operations
        Models::CloudResponse createVM(const std::string& name, const std::string& sku, const std::string& region, const std::string& osImage, const std::string& publicKeyId, const std::string& initScript);
        Models::CloudResponse deleteVM(const std::string& id);
        Models::CloudResponse getVM(const std::string& id);
        Models::CloudResponse listVMs(const std::string& filterName = "");
        Models::CloudResponse listVMLocations(const std::string& filterSku = "");
        Models::CloudResponse listVMOSImages(const std::string& filterSku = "");
        Models::CloudResponse listVMSKUs(const std::string& filterSku = "");
        Models::CloudResponse restartVM(const std::string& id);
        Models::CloudResponse resumeVM(const std::string& id);
        Models::CloudResponse suspendVM(const std::string& id);

        // Provider-scoped AWS, GCP and Azure compute lifecycle operations.
        Models::CloudResponse getProviderComputeStatus();
        Models::CloudResponse listProviderInstances(const std::string& provider,
                                                    const std::string& scope,
                                                    const std::string& region = "");
        Models::CloudResponse createProviderInstance(const nlohmann::json& request);
        Models::CloudResponse actOnProviderInstance(const nlohmann::json& request);
        Models::CloudResponse getProviderComputeJob(const std::string& jobId);

        // OpenShift / OpenStack / Proxmox Continuum Operations (via provider portal APIs)
        Models::CloudResponse getServerHealth();
        Models::CloudResponse getServerVersion();
        Models::CloudResponse getGailApiIssues();
        Models::CloudResponse getGailTrainerStatus(int limit = 10);
        Models::CloudResponse getGailTradingOverview(int historyLimit = -1, int logLimit = -1);
        Models::CloudResponse getGailTradingStatus();
        Models::CloudResponse getGailTradingPortfolio();
        Models::CloudResponse getGailTradingPositions();
        Models::CloudResponse getGailTradingHistory(int limit = -1);
        Models::CloudResponse getGailTradingLogs(int limit = -1);
        Models::CloudResponse getGailTradingExchanges();
        Models::CloudResponse getGailTradingCurrencies();
        Models::CloudResponse getGailTradingConfig();
        Models::CloudResponse setGailTradingConfig(const nlohmann::json& config);
        Models::CloudResponse pauseGailTrading(const nlohmann::json& body = nlohmann::json::object());
        Models::CloudResponse resumeGailTrading(const nlohmann::json& body = nlohmann::json::object());
        Models::CloudResponse overrideGailTrading(const nlohmann::json& body);
        Models::CloudResponse evaluateGailTrading(const nlohmann::json& body = nlohmann::json::object());
        Models::CloudResponse listOpenShiftResources();
        Models::CloudResponse listOpenShiftClusters();
        Models::CloudResponse getOpenShiftClusterDetails(const std::string& idOrName);
        Models::CloudResponse requestOpenShiftCluster(const std::string& name,
                                                      const std::string& organization,
                                                      int gpuCount,
                                                      const std::string& architecture,
                                                      const std::string& region,
                                                      const std::string& provider,
                                                      const std::vector<std::string>& burstTargets);
        Models::CloudResponse listOpenStackResources();
        Models::CloudResponse listOpenStackClusters();
        Models::CloudResponse getOpenStackClusterDetails(const std::string& idOrName);
        Models::CloudResponse requestOpenStackCluster(const std::string& name,
                                                      const std::string& organization,
                                                      int gpuCount,
                                                      const std::string& architecture,
                                                      const std::string& region,
                                                      const std::string& provider,
                                                      const std::vector<std::string>& burstTargets);
        Models::CloudResponse listProxmoxResources();
        Models::CloudResponse listProxmoxClusters();
        Models::CloudResponse getProxmoxClusterDetails(const std::string& idOrName);
        Models::CloudResponse requestProxmoxCluster(const std::string& name,
                                                    const std::string& organization,
                                                    int gpuCount,
                                                    const std::string& architecture,
                                                    const std::string& region,
                                                    const std::string& provider,
                                                    const std::vector<std::string>& burstTargets);

        // Node Recruitment
        Models::CloudResponse recruitNode(const nlohmann::json& requestPayload);

        // Tracey Operations
        Models::CloudResponse traceyHeartbeat(const nlohmann::json& heartbeatPayload);
        Models::CloudResponse listTraceyAgents();
        Models::CloudResponse getTraceyAnalytics(int windowSeconds = -1, int bucketSeconds = -1, int logLimit = -1);
        Models::CloudResponse getTraceyFleet(const TraceySimulationQuery& simulation = TraceySimulationQuery{});
        Models::CloudResponse getTraceyAdaptive(const std::string& policy = "");
        Models::CloudResponse getTraceyCveStatus();
        Models::CloudResponse getTraceyAssessmentFleet();
        Models::CloudResponse getTraceyAssessmentPlan(const std::string& agentId);
        Models::CloudResponse submitTraceyAssessmentReport(const std::string& agentId, const nlohmann::json& reportPayload);
        Models::CloudResponse getTraceyAiLabStatus();
        Models::CloudResponse submitTraceyAiLabReport(const nlohmann::json& reportPayload);
        Models::CloudResponse listTraceyRacks();
        Models::CloudResponse getTraceyRackDetails(const std::string& rackId,
                                                   const TraceySimulationQuery& simulation = TraceySimulationQuery{});
        Models::CloudResponse getTraceyAgentAnalysis(const std::string& agentId,
                                                     int windowSeconds = -1,
                                                     int bucketSeconds = -1,
                                                     int logLimit = -1);
        Models::CloudResponse getTraceyAgentServer(const std::string& agentId,
                                                   const TraceySimulationQuery& simulation = TraceySimulationQuery{});
        Models::CloudResponse getTraceyAgentGpu(const std::string& agentId,
                                                const std::string& gpuId,
                                                const TraceySimulationQuery& simulation = TraceySimulationQuery{});
        Models::CloudResponse getTraceyAgentCompromise(const std::string& agentId);
        Models::CloudResponse controlTraceyAgent(const std::string& agentId, const nlohmann::json& controlPayload);
        Models::CloudResponse getTraceyAgentDeepDive(const std::string& agentId);

        // AARNN Operations
        Models::CloudResponse aarnnEndpoints();
        Models::CloudResponse aarnnInventory(const std::string& clusterId = "",
                                             const std::string& orchestratorId = "");
        Models::CloudResponse aarnnProxy(const std::string& plane,
                                         const std::string& method,
                                         const std::string& path,
                                         const nlohmann::json& jsonPayload = nlohmann::json(),
                                         const std::string& rawBody = "",
                                         const std::string& contentType = "",
                                         const std::string& clusterId = "",
                                         const std::string& orchestratorId = "");
        Models::CloudResponse aarnnRuntimeResources();

        // Allowlisted GitHub Actions task control through Continuum.
        Models::CloudResponse getGithubActionsWorkflow(const std::string& workflowId = {});
        // Allowlisted SwarmHPC site playbooks, run by the estate deploy runner.
        Models::CloudResponse getDeployPlaybooks();
        Models::CloudResponse getDeployRuns(const std::string& limit = {});
        Models::CloudResponse queueDeployRun(const std::string& playbook, bool apply);
        Models::CloudResponse getDeployRun(const std::string& runId);
        Models::CloudResponse getDeployRunLog(const std::string& runId);
        Models::CloudResponse dispatchGithubActionsTask(const nlohmann::json& request);
        Models::CloudResponse getGithubActionsTask(const std::string& taskId);
        Models::CloudResponse getGithubActionsRun(const std::string& runId, const std::string& taskId);
        Models::CloudResponse cancelGithubActionsRun(const std::string& runId, const std::string& taskId);
        Models::CloudResponse downloadGithubActionsRunResult(const std::string& runId,
                                                              const std::string& taskId,
                                                              const std::string& outputPath);

        // Server-side Connection Management
        Models::CloudResponse getServerConnectionStatus();
        Models::CloudResponse makeServerConnection(const std::string& name, const std::string& endpoint, bool setDefault);
        Models::CloudResponse dropServerConnection(const std::string& name);
        Models::CloudResponse listServerConnections();
        Models::CloudResponse selectServerConnection(const std::string& name);

        // Connection Management
        Models::CloudResponse getConnectionStatus();
        Models::CloudResponse makeConnection(const std::string& name, const std::string& endpoint, bool setDefault);
        Models::CloudResponse makeConnection(const std::string& name, const std::string& endpoint, bool setDefault, const std::string& token);
        Models::CloudResponse dropConnection(const std::string& name);
        Models::CloudResponse listConnections();
        Models::CloudResponse selectConnection(const std::string& name);
        Models::CloudResponse unsetDefaultConnection();
        bool hasDefaultConnection() const;
        std::optional<Models::Connection> getDefaultConnection() const;
        Models::CloudResponse setConnectionToken(const std::string& name, const std::string& token);
        Models::CloudResponse clearConnectionToken(const std::string& name);

    private:
        std::unique_ptr<httplib::Client> cli;

        // Normalize transport results and server payloads into CLI-facing responses.
        Models::CloudResponse processHttpResponse(httplib::Result& res, const std::string& successMessage) const;
        Models::CloudResponse processHttpResponse(httplib::Result& res, const std::string& successMessage, const nlohmann::json& dataPayload) const;
        Models::CloudResponse waitForProviderComputeJob(httplib::Result& submission,
                                                        const std::string& successMessage) const;

        std::vector<Models::Connection> connections;
        std::string currentConnectionName;
        std::string configFilePath;

        // Local connection profile persistence (`~/.nmc/config.json`).
        void loadConnections(bool showMessage);
        void saveConnections(bool showMessage);

        /**
         * Resolve bearer token precedence:
         * 1) OIDC env vars
         * 2) generic bearer env vars
         * 3) active/default connection token
         * 4) legacy auth env vars
         */
        std::string resolveAuthToken() const;

        // Apply default Authorization header to current client / temporary clients.
        void applyAuthHeaders();
        void applyAuthHeaders(httplib::Client& client, const std::string& token) const;

        // Parsed, in-memory copy of serialized connection state.
        nlohmann::json connectionsConfig;

        // Fallback endpoint when no default saved connection is active.
        std::string host;
        int port;
    };

} // namespace NMC::Core

#endif // NMC_CORE_CLOUD_API_CLIENT_H
