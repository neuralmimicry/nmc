// server/APIRoutes.h
#pragma once

#include <httplib.h>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <nlohmann/json.hpp>
#include <memory> // Required for std::unique_ptr
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include <thread>
#include <atomic>
#include <deque>
#include <functional>
#include <filesystem>

// Include data models
#include "../Models/Bucket.h"
#include "../Models/K8sCluster.h"
#include "../Models/SSHKey.h"
#include "../Models/VM.h"
#include "../Models/Connection.h"
#include "../Models/CloudResponse.h"
#include "OpenStackClient.h"
#include "OpenShiftClient.h"
#include "ProxmoxClient.h"
#include "OIDCValidator.h"
#include "ProviderComputeJobManager.h"
#include "ServerStateStore.h"
#include "BoundedLruCache.h"
#include "NetSecurity.h"
#include "TraceyCVEIntel.h"
#include "TraceyDiscoveryAuth.h"
#include "TraceyStateStore.h"

// Forward declaration for K8sHandlers to avoid circular includes

namespace NMC::Server {
    class K8sHandlers; // Forward declaration
    class DeviceManagement; // Forward declaration
    namespace HostMaintenance {
        class Engine;
        class EstatePorts;
    }
    namespace DeployRuns {
        class Queue;
    }
}



namespace NMC::Server {

    /**
     * @brief APIRoutes class manages and registers all API endpoints for the server.
     *
     * This class is responsible for setting up HTTP route handlers, processing requests,
     * and managing data for various cloud resources (Buckets, K8s, Models, SSH, VMs).
     * It also provides utility functions for logging and sending structured JSON responses.
     */
    class APIRoutes {
    public:
        /**
         * @brief Constructor for APIRoutes.
         * @param svr Reference to the httplib::Server instance to register routes on.
         */
        APIRoutes(httplib::Server& svr);

        /**
         * @brief Locks the files with the saved state for this process.
         *
         * main() calls this before the constructor, which reads them.
         * @param why Why the server must not start, when the result is false.
         */
        static bool lockStateFiles(std::string& why);

        /**
         * @brief Destructor for APIRoutes.
         *
         * This destructor is explicitly declared here and defined in APIRoutes.cpp
         * to allow for proper destruction of members like std::unique_ptr<K8sHandlers>
         * where the full definition of K8sHandlers is needed.
         */
        ~APIRoutes();

    private:
        using RouteGuard = std::function<bool(const httplib::Request&, httplib::Response&)>;

        // data storage for various resources
        std::vector<Models::Bucket> buckets;
        std::vector<Models::K8sCluster> k8sClusters;
        std::vector<Models::SSHKey> sshKeys;
        std::vector<Models::VM> vms;
        std::vector<Models::Connection> connections;
        std::string currentConnectionName;
        std::unordered_map<std::string, Models::VClusterConfig> vclusterConfigs; // config_id -> VClusterConfig
        struct TraceyAgent {
            std::string agentId;
            std::string cluster;
            std::string status;
            std::string version;
            std::string host;
            std::string source;
            std::string announceAddr;
            std::string statusAddr;
            std::string linkState;
            std::string linkSecurity;
            std::string lastError;
            nlohmann::json metrics;
            nlohmann::json capabilities;
            int64_t lastSeenEpochMs{0};
            int64_t lastAnnouncementEpochMs{0};
            int64_t lastQueryEpochMs{0};
            int64_t nextQueryEpochMs{0};
            int queryFailures{0};
            bool stale{false};
            bool statusReachable{false};
            /// The last discovery announcement carried a signature field.
            bool signaturePresent{false};
            /// The last discovery announcement's signature verified against
            /// a configured trusted key (NMC_TRACEY_DISCOVERY_SHARED_KEYS).
            bool signatureVerified{false};
            /// statusAddr came from a trusted source: a verified announcement,
            /// an authenticated heartbeat, operator provisioning/bootstrap
            /// config, or a peer hint returned by a trusted agent. Only a
            /// trusted address can receive the Tracey status bearer token,
            /// and an untrusted source can never replace a trusted address.
            bool statusAddrTrusted{false};
            /// Which source last set statusAddr (for status output and audit).
            std::string statusAddrOrigin;
            /// ts_ms of the newest verified announcement; older or equal
            /// timestamps are replays and are dropped.
            int64_t lastAnnouncementTsMs{0};
            bool coordinator{false};
            int64_t coordinatorEpoch{0};
            int64_t score{0};
            int64_t lastProbeAlertTsMs{0};
            std::string lastProbeAlertFingerprint;
        };
        struct TraceyRequirement {
            std::string key;
            std::string resourceType;
            std::string resourceName;
            std::string region;
            std::string expectedAgentId;
            std::string expectedStatusAddr;
            int64_t createdEpochMs{0};
        };
        struct TraceyStatusSample {
            int64_t tsMs{0};
            std::string status;
            bool stale{false};
            bool statusReachable{false};
            int queryFailures{0};
            bool coordinator{false};
            int64_t score{0};
            int probeWatchTotalObservations{0};
            int probeWatchTotalAlerts{0};
            int probeWatchDistinctSources{0};
            int probeWatchRecentAlerts{0};
            int probeWatchHighAlerts{0};
            int probeWatchMediumAlerts{0};
            int probeWatchUnauthorizedControlAlerts{0};
            int probeWatchCooperativeAlerts{0};
            int probeWatchAlertedSurfaces{0};
            int tracey_guardProbeFailures{0};
            int tracey_guardProbeErrors{0};
            int tracey_guardQuarantined{0};
            int tracey_guardRemoteFaults{0};
            int loaderThreatLocalProviders{0};
            int loaderThreatLocalArtifacts{0};
            int loaderThreatBlockedProviders{0};
            int loaderThreatBlockedArtifacts{0};
            int loaderThreatRemoteReporters{0};
            std::string networkCollectorBackend;
            double networkAttributedTotalBps{0.0};
            double networkCrossNetworkBps{0.0};
            int networkActiveFlows{0};
            int networkListeners{0};
            int networkEstimatedFlows{0};
            int networkUdpActiveFlows{0};
            int64_t networkUdpDropDelta{0};
            double networkUdpEstimatedTotalBps{0.0};
            double networkAttributionConfidence{0.0};
            double networkLatencyPressure{0.0};
            double networkQueuePressure{0.0};
            double networkTrafficGrowthPctPerMin{0.0};
            double networkCrossGrowthPctPerMin{0.0};
            double networkFlowGrowthPctPerMin{0.0};
            double projectedTotalBps5m{0.0};
            double projectedTotalBps15m{0.0};
            double projectedCrossNetworkBps5m{0.0};
            double projectedCrossNetworkBps15m{0.0};
            double projectedActiveFlows5m{0.0};
            double projectedActiveFlows15m{0.0};
            double estimatedNetworkBps{0.0};
            double estimatedPowerW{0.0};
            std::string source;
        };
        struct TraceyAgentLogEntry {
            int64_t tsMs{0};
            std::string level;
            std::string category;
            std::string message;
            nlohmann::json context;
        };
        struct AiLabReport {
            std::string scenarioId;
            std::string scenarioName;
            std::string status;
            std::string evidenceRoot;
            int64_t receivedEpochMs{0};
            int64_t startedEpochMs{0};
            int64_t finishedEpochMs{0};
            int actionsProposed{0};
            int actionsExecuted{0};
            int policyRejections{0};
            int approvalsRequired{0};
            int eventsEmitted{0};
            nlohmann::json payload;
        };
        struct AarnnOrchestratorRecord {
            std::string orchestratorId;
            std::string clusterId;
            std::string grpcUrl;
            std::string host;
            int port{0};
            std::string source;
            std::string discoveryProtocol;
            std::string lastError;
            nlohmann::json statusCache;
            int64_t firstSeenEpochMs{0};
            int64_t lastSeenEpochMs{0};
            int64_t lastPolledEpochMs{0};
            int64_t nextPollEpochMs{0};
            bool stale{false};
            bool statusReachable{false};
        };
        struct RecruitCapacityAssessment {
            bool sameHardware{false};
            bool allowed{true};
            std::string source;
            std::string reason;
            nlohmann::json details;
        };
        std::unordered_map<std::string, TraceyAgent> traceyAgents;
        std::unordered_map<std::string, TraceyRequirement> traceyRequirements;
        std::unordered_map<std::string, std::deque<TraceyStatusSample>> traceyAgentHistory;
        std::unordered_map<std::string, std::deque<TraceyAgentLogEntry>> traceyAgentLogs;
        std::deque<AiLabReport> aiLabReports;
        std::unordered_map<std::string, AarnnOrchestratorRecord> aarnnOrchestrators;
        int64_t traceyStaleAfterSeconds;
        bool traceyEnforceManagedResources;
        bool traceyDiscoveryEnabled;
        bool traceyAllowPublicAddr;
        bool traceyTlsVerify;
        bool traceyRequireSignature;
        int64_t traceyRequirementGraceSeconds;
        std::string traceyDiscoveryBindAddr;
        int traceyDiscoveryPort;
        int64_t traceyDiscoveryMaxAgeMs;
        int64_t traceyStatusPollMs;
        int64_t traceyStatusTimeoutMs;
        int64_t traceyStatusMaxBackoffMs;
        size_t traceyHistoryMaxSamples;
        size_t traceyAgentLogMaxEntries;
        size_t aiLabReportMaxEntries;
        std::string traceyStatusBearerToken;
        /// Trusted Tracey discovery keys; announcements must verify against
        /// one of them (see TraceyDiscoveryAuth.h).
        TraceyDiscovery::Keyring traceyDiscoveryKeyring;
        /// Destinations that may receive traceyStatusBearerToken. Every
        /// resolved address of a trusted status endpoint must fall inside it.
        NetSecurity::CidrAllowlist traceyStatusBearerCidrs;
        /// Upper bound on tracked agents created by discovery or peer hints.
        size_t traceyMaxAgents{2048};
        /// Upper bound on a Tracey status/control/deep-dive response body.
        size_t traceyStatusMaxBodyBytes{1048576};
        /// Why the discovery listener is not running ("" when it is).
        std::string traceyDiscoveryInactiveReason;
        /// Counters for refused announcements, exposed in Tracey status.
        std::atomic<uint64_t> traceyDiscoveryRejectedSignature{0};
        std::atomic<uint64_t> traceyDiscoveryRejectedMalformed{0};
        std::atomic<uint64_t> traceyDiscoveryRejectedReplay{0};
        std::atomic<uint64_t> traceyDiscoveryRejectedCapacity{0};
        std::atomic<int64_t> traceyDiscoveryLastRejectLogMs{0};
        std::string traceyLocalAgentId;
        std::thread traceyDiscoveryThread;
        std::atomic<bool> stopTraceyDiscovery;
        TraceyCVEIntel traceyCveIntel;
        std::unique_ptr<ServerStateStore> serverStateStore;
        std::unique_ptr<ProviderComputeJobManager> providerComputeJobs;
        std::unique_ptr<TraceyStateStore> traceyStateStore;
        bool aarnnDiscoveryEnabled;
        bool aarnnAllowPublicAddr;
        std::string aarnnDiscoveryBindAddr;
        int aarnnDiscoveryPort;
        int64_t aarnnStaleAfterSeconds;
        int64_t aarnnStatusPollMs;
        int64_t aarnnStatusTimeoutMs;
        std::thread aarnnDiscoveryThread;
        std::atomic<bool> stopAarnnDiscovery;

        std::mutex dataMutex; // Mutex to protect access to data in a multi-threaded environment

        // Compliance-related settings
        std::string authToken;
        bool authRequired;
        size_t maxBodyBytes;
        bool docsEnabled;
        std::string authMode;
        std::unique_ptr<OIDCValidator> oidcValidator;
        enum class CentralAuthValidationStatus {
            authenticated,
            unauthenticated,
            unavailable
        };
        struct CentralAuthCacheEntry {
            CentralAuthValidationStatus status{CentralAuthValidationStatus::unauthenticated};
            bool authenticated{false};
            std::string user;
            nlohmann::json claims = nlohmann::json::object();
            int64_t expiresAtMs{0};
        };
        std::string centralAuthSessionUrl;
        std::string centralAuthLoginUrl;
        int64_t centralAuthCacheTtlMs{15000};
        /// How long a token Customers refused (401/403) stays refused locally
        /// (NMC_CENTRAL_AUTH_NEGATIVE_CACHE_TTL_MS).
        int64_t centralAuthNegativeCacheTtlMs{15000};
        int64_t centralAuthTimeoutMs{3000};
        bool centralAuthTlsVerify{true};
        /// Distinct tokens that may be looked up at once
        /// (NMC_CENTRAL_AUTH_MAX_INFLIGHT); beyond it callers get 503 at once
        /// instead of each opening another connection to Customers.
        size_t centralAuthMaxInflight{32};
        /// Accepted and refused lookups are cached separately, keyed by the
        /// SHA-256 of the token, each with an LRU bound
        /// (NMC_CENTRAL_AUTH_CACHE_MAX_ENTRIES): random tokens can only churn
        /// the refused cache and can never evict a valid session.
        mutable BoundedLruCache<CentralAuthCacheEntry> centralAuthAcceptedCache{4096};
        mutable BoundedLruCache<CentralAuthCacheEntry> centralAuthRefusedCache{4096};
        mutable std::unordered_set<std::string> centralAuthTokensInFlight;
        mutable std::mutex centralAuthCacheMutex;
        mutable std::condition_variable centralAuthCacheChanged;

        // Utility methods for common server operations
        void logRequest(const httplib::Request& req, const httplib::Response& res) const;

        /**
         * @brief Sends a JSON response to the client.
         * @param res The HTTP response object.
         * @param apiResponse The CloudResponse object containing success status, message, and data.
         */
        void sendJsonResponse(httplib::Response& res, const Models::CloudResponse& apiResponse) const;

        /**
         * @brief Sends an error JSON response to the client with a specific HTTP status code.
         * @param res The HTTP response object.
         * @param status The HTTP status code to send (e.g., 400, 404, 500).
         * @param message The error message.
         */
        void sendErrorResponse(httplib::Response& res, int status, const std::string& message) const;

        void handleGetConnectionStatus(const httplib::Request& req, httplib::Response& res);
        void handleMakeConnection(const httplib::Request& req, httplib::Response& res);
        void handleDropConnection(const httplib::Request& req, httplib::Response& res);
        void handleListConnections(const httplib::Request& req, httplib::Response& res);
        void handleSelectConnection(const httplib::Request& req, httplib::Response& res);

        // Security helpers (optional auth, request ID, and payload limits)
        void ensureRequestId(const httplib::Request& req, httplib::Response& res) const;
        bool enforceBodyLimit(const httplib::Request& req, httplib::Response& res) const;
        bool authorizeOrReject(const httplib::Request& req, httplib::Response& res) const;
        /// Notes for the access log that the guard let this request's caller through.
        void markCallerLetThrough() const;
        std::string extractAuthToken(const httplib::Request& req) const;
        /// Constant-time comparison with NMC_AUTH_TOKEN (false when unset).
        bool matchesStaticToken(const std::string& token) const;
        nlohmann::json centralAuthClaimsJson(const CentralAuthCacheEntry& entry) const;
        CentralAuthValidationStatus validateCentralAuthToken(const std::string& token, nlohmann::json* claimsOut = nullptr) const;
        void registerDocsAndAuthRoutes(httplib::Server& svr, const RouteGuard& guard);
        void registerControlMetadataRoutes(httplib::Server& svr, const RouteGuard& guard);
        void registerDomainCrudRoutes(httplib::Server& svr, const RouteGuard& guard);
        void registerReleaseOperateRoutes(httplib::Server& svr, const RouteGuard& guard);
        void registerDomainProxyRoutes(httplib::Server& svr, const RouteGuard& guard);
        void registerTraceyRoutes(httplib::Server& svr, const RouteGuard& guard);
        void registerGitHubActionsRoutes(httplib::Server& svr, const RouteGuard& guard);
        void registerHostMaintenanceRoutes(httplib::Server& svr, const RouteGuard& guard);
        void initHostMaintenance();
        static std::filesystem::path hostMaintenanceStateFile();
        void registerDeployRoutes(httplib::Server& svr, const RouteGuard& guard);
        void initDeployRuns();
        void handleHostMaintenanceList(const httplib::Request& req, httplib::Response& res);
        void handleHostMaintenanceStatus(const httplib::Request& req, httplib::Response& res);
        void handleHostMaintenanceMutation(const httplib::Request& req, httplib::Response& res, const std::string& operation);
        void handleGitHubActionsWorkflow(const httplib::Request& req, httplib::Response& res);
        void handleGitHubActionsDispatch(const httplib::Request& req, httplib::Response& res);
        void handleGitHubActionsTask(const httplib::Request& req, httplib::Response& res);
        void handleGitHubActionsRun(const httplib::Request& req, httplib::Response& res);
        void handleGitHubActionsCancel(const httplib::Request& req, httplib::Response& res);
        void handleGitHubActionsResult(const httplib::Request& req, httplib::Response& res);
        // The account the guard let through, for a record of what it did.
        std::string requestActor() const;
        void handleAuthLogin(const httplib::Request& req, httplib::Response& res);
        void handleAuthSession(const httplib::Request& req, httplib::Response& res);

        // --- Bucket Handlers ---
        void handleCreateBucket(const httplib::Request& req, httplib::Response& res);
        void handleDeleteBucket(const httplib::Request& req, httplib::Response& res);
        void handleGetBucket(const httplib::Request& req, httplib::Response& res);
        void handleListBuckets(const httplib::Request& req, httplib::Response& res);
        void handleListBucketLocations(const httplib::Request& req, httplib::Response& res);
        void handleListBucketTypes(const httplib::Request& req, httplib::Response& res);
        void handleResetBucketKey(const httplib::Request& req, httplib::Response& res);

        // --- Model Handlers ---
        void handleUploadModel(const httplib::Request& req, httplib::Response& res);

        // --- SSH Key Handlers ---
        void handleCreateSSHKey(const httplib::Request& req, httplib::Response& res);
        void handleDeleteSSHKey(const httplib::Request& req, httplib::Response& res);
        void handleGetSSHKey(const httplib::Request& req, httplib::Response& res);
        void handleListSSHKeys(const httplib::Request& req, httplib::Response& res);

        // --- VM Handlers ---
        void handleCreateVM(const httplib::Request& req, httplib::Response& res);
        void handleProviderComputeStatus(const httplib::Request& req, httplib::Response& res);
        void handleProviderComputeList(const httplib::Request& req, httplib::Response& res);
        void handleProviderComputeCreate(const httplib::Request& req, httplib::Response& res);
        void handleProviderComputeAction(const httplib::Request& req, httplib::Response& res);
        void handleProviderComputeJob(const httplib::Request& req, httplib::Response& res);
        void submitProviderComputeJob(const std::string& operation,
                                      const nlohmann::json& request,
                                      const httplib::Request& req,
                                      httplib::Response& res);
        void handleDeleteVM(const httplib::Request& req, httplib::Response& res);
        void handleGetVM(const httplib::Request& req, httplib::Response& res);
        void handleListVMs(const httplib::Request& req, httplib::Response& res);
        void handleListVMLocations(const httplib::Request& req, httplib::Response& res);
        void handleListVMOSImages(const httplib::Request& req, httplib::Response& res);
        void handleListVMSKUs(const httplib::Request& req, httplib::Response& res);
        void handleRestartVM(const httplib::Request& req, httplib::Response& res);
        void handleResumeVM(const httplib::Request& req, httplib::Response& res);
        void handleSuspendVM(const httplib::Request& req, httplib::Response& res);

        // --- OpenShift Handlers ---
        void handleOpenShiftResources(const httplib::Request& req, httplib::Response& res);
        void handleOpenShiftClusters(const httplib::Request& req, httplib::Response& res);
        void handleOpenShiftClusterDetails(const httplib::Request& req, httplib::Response& res);
        void handleOpenShiftRequestCluster(const httplib::Request& req, httplib::Response& res);
        void handleOpenStackResources(const httplib::Request& req, httplib::Response& res);
        void handleOpenStackClusters(const httplib::Request& req, httplib::Response& res);
        void handleOpenStackClusterDetails(const httplib::Request& req, httplib::Response& res);
        void handleOpenStackRequestCluster(const httplib::Request& req, httplib::Response& res);
        void handleProxmoxResources(const httplib::Request& req, httplib::Response& res);
        void handleProxmoxClusters(const httplib::Request& req, httplib::Response& res);
        void handleProxmoxClusterDetails(const httplib::Request& req, httplib::Response& res);
        void handleProxmoxRequestCluster(const httplib::Request& req, httplib::Response& res);
        void handleServerVersion(const httplib::Request& req, httplib::Response& res);
        void handleTraceyHeartbeat(const httplib::Request& req, httplib::Response& res);
        void handleListTraceyAgents(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAnalytics(const httplib::Request& req, httplib::Response& res);
        void handleTraceyFleet(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAdaptive(const httplib::Request& req, httplib::Response& res);
        void handleListTraceyRacks(const httplib::Request& req, httplib::Response& res);
        void handleTraceyRackDetails(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAgentAnalysis(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAgentServer(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAgentGpu(const httplib::Request& req, httplib::Response& res);
        void handleTraceyCveStatus(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAssessmentFleet(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAssessmentPlan(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAssessmentReport(const httplib::Request& req, httplib::Response& res);
        void handleAiLabStatus(const httplib::Request& req, httplib::Response& res);
        void handleAiLabReport(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAgentCompromise(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAgentControl(const httplib::Request& req, httplib::Response& res);
        void handleTraceyAgentDeepDive(const httplib::Request& req, httplib::Response& res);
        void handleAarnnEndpoints(const httplib::Request& req, httplib::Response& res);
        void handleAarnnInventory(const httplib::Request& req, httplib::Response& res);
        void handleAarnnRuntimeResources(const httplib::Request& req, httplib::Response& res);
        void handleAarnnProxy(const httplib::Request& req,
                              httplib::Response& res,
                              const std::string& plane,
                              const nlohmann::json* fixedPayload = nullptr);
        nlohmann::json buildAarnnEndpointsPayload(std::string& errorOut);
        nlohmann::json buildAarnnInventoryPayload(const std::string& clusterId,
                                                 const std::string& orchestratorId,
                                                 std::string& errorOut);
        bool resolveAarnnEndpoint(const std::string& plane,
                                  std::string& endpointOut,
                                  nlohmann::json& endpointInfoOut,
                                  std::string& errorOut);
        bool resolveAarnnOrchestratorTarget(const std::string& clusterId,
                                           const std::string& orchestratorId,
                                           nlohmann::json& targetOut,
                                           std::string& errorOut);
        bool fetchAarnnStatusViaControlPlane(const std::string& grpcUrl,
                                             int64_t nowMs,
                                             nlohmann::json& statusOut,
                                             std::string& errorOut);
        nlohmann::json buildTraceyContinuumAgentView(const TraceyAgent& agent, int64_t nowMs) const;
        nlohmann::json buildTraceyFleetViewFromAgents(const std::vector<nlohmann::json>& agentViews,
                                                      int64_t nowMs) const;
        RecruitCapacityAssessment assessRecruitCapacity(const std::string& host);
        void handleRecruitNode(const httplib::Request& req, httplib::Response& res);
        void runTraceyDiscoveryLoop();
        void runAarnnDiscoveryLoop();
        void ingestAarnnDiscoveryAnnouncement(const std::string& payload,
                                              const std::string& senderAddress,
                                              int64_t receivedAtMs);
        void pollAarnnOrchestratorStatus(const std::string& mapKey, const std::string& grpcUrl, int64_t nowMs);
        void markAarnnStaleOrchestrators(int64_t nowMs);
        /// Entry point for one UDP datagram: parses it and, unless signature
        /// enforcement was explicitly disabled, verifies its keyed BLAKE3
        /// signature before anything is stored. Refused datagrams only bump
        /// counters and a rate-limited log line.
        void ingestTraceyDiscoveryDatagram(std::string_view datagram, const std::string& senderAddress, int64_t receivedAtMs);
        /// Applies an announcement. @p verified is true only for payloads
        /// whose signature verified; an unverified payload never replaces a
        /// trusted status address and never makes an address trusted.
        void ingestTraceyDiscoveryAnnouncement(const nlohmann::json& payload,
                                               const std::string& senderAddress,
                                               int64_t receivedAtMs,
                                               bool verified);
        void pollTraceyStatus(const std::string& agentId, const std::string& statusAddr, bool statusAddrTrusted, int64_t nowMs);
        /// Outcome of one bounded request to a Tracey agent endpoint.
        struct TraceyHttpResult {
            bool transportOk{false};
            std::string error;
            int status{0};
            std::string body;
            bool truncated{false};
            bool credentialAttached{false};
            std::string credentialNote;
        };
        /// Sends one request to a Tracey agent. The status bearer token is
        /// attached only when @p statusAddrTrusted is true and every resolved
        /// address of the endpoint lies inside NMC_TRACEY_STATUS_BEARER_CIDRS;
        /// the connection is then pinned to the checked address so DNS cannot
        /// be rebound between the check and the connect. The response body is
        /// capped at traceyStatusMaxBodyBytes.
        /// @p statusAddr is the agent's normalised status endpoint and
        /// @p path the full request path built from it.
        TraceyHttpResult sendTraceyAgentRequest(const std::string& statusAddr,
                                                const std::string& method,
                                                const std::string& path,
                                                httplib::Headers headers,
                                                const std::string& body,
                                                bool statusAddrTrusted) const;
        void markTraceyStaleAgents(int64_t nowMs);
        void appendTraceyStatusSampleLocked(const TraceyAgent& agent, int64_t tsMs, const std::string& source);
        void appendTraceyProbeWatchLogsLocked(TraceyAgent& agent, int64_t nowMs);
        void appendTraceyAgentLogLocked(const std::string& agentId,
                                        int64_t tsMs,
                                        const std::string& level,
                                        const std::string& category,
                                        const std::string& message,
                                        nlohmann::json context = nlohmann::json::object());
        bool extractTraceyProvisioningRequest(const nlohmann::json& payload,
                                             std::string& agentIdOut,
                                             std::string& statusAddrOut,
                                             std::string& reasonOut) const;
        void upsertTraceyRequirementLocked(const std::string& resourceType,
                                           const std::string& resourceName,
                                           const std::string& region,
                                           const std::string& agentId,
                                           const std::string& statusAddr,
                                           int64_t nowMs);
        void removeTraceyRequirementLocked(const std::string& resourceType, const std::string& resourceName);
        nlohmann::json buildServerStateSnapshotLocked(int64_t nowMs) const;
        void restoreServerStateSnapshotLocked(const nlohmann::json& snapshot);
        void scheduleServerStateSnapshot(int64_t nowMs);
        void recordServerStateEvent(const std::string& entityType,
                                    const std::string& entityKey,
                                    const std::string& action,
                                    int64_t tsMs,
                                    nlohmann::json payload);
        // What a recorded change is called: "[label] {...}" in the log, the
        // other two in the event store.
        struct ChangeKind {
            std::string label;
            std::string entityType;
            std::string action;
        };
        // Writes "[label] {...}" with the account and the request id to the log
        // and returns the JSON.
        std::string logChange(const std::string& label, const std::string& actor,
                              const httplib::Response& res, nlohmann::json change) const;
        // For a bucket or a connection, whose event is stored elsewhere: its
        // name and what was done, nothing else of what it holds.
        void logRegistryChange(const std::string& entity, const std::string& name, const std::string& action,
                               const httplib::Response& res) const;
        // Records who changed what. The change has only named fields, never
        // a request body or free text (see namedFields).
        void recordChange(const ChangeKind& kind, const std::string& target, const std::string& actor,
                          const httplib::Response& res, nlohmann::json change);
        // For the Kubernetes handlers, which call it once a change of a
        // Deployment is accepted.
        std::function<void(const nlohmann::json&)> deploymentChangeRecorder(
                const ChangeKind& kind, const httplib::Response& res);
        void proxyGailTradingChange(const httplib::Request& req, httplib::Response& res,
                                    const std::string& operation);
        nlohmann::json buildTraceyStateSnapshotLocked(int64_t nowMs) const;
        void restoreTraceyStateSnapshotLocked(const nlohmann::json& snapshot);
        void scheduleTraceyStateSnapshotLocked(int64_t nowMs);
        nlohmann::json traceyAgentToJson(const TraceyAgent& agent) const;
        nlohmann::json traceyRequirementToJson(const TraceyRequirement& requirement) const;
        nlohmann::json traceyStatusSampleToJson(const TraceyStatusSample& sample) const;
        nlohmann::json traceyAgentLogToJson(const TraceyAgentLogEntry& entry) const;
        nlohmann::json aiLabReportToJson(const AiLabReport& report) const;
        TraceyAgent traceyAgentFromJson(const nlohmann::json& payload) const;
        TraceyRequirement traceyRequirementFromJson(const nlohmann::json& payload) const;
        TraceyStatusSample traceyStatusSampleFromJson(const nlohmann::json& payload) const;
        TraceyAgentLogEntry traceyAgentLogFromJson(const nlohmann::json& payload) const;
        AiLabReport aiLabReportFromJson(const nlohmann::json& payload) const;

        // Declare an instance of K8sHandlers
        std::unique_ptr<K8sHandlers> k8sHandlers;
        std::unique_ptr<DeviceManagement> deviceManagement;
        // Planned host maintenance (drain -> maintain -> rejoin). The ports
        // outlive the engine that drives them; ~APIRoutes stops the engine
        // and clears the DeviceManagement power-action gate first.
        std::unique_ptr<HostMaintenance::EstatePorts> hostMaintenancePorts;
        std::unique_ptr<HostMaintenance::Engine> hostMaintenance;
        std::string hostMaintenanceConfigError;
        // Allowlisted playbook runs, carried out by the estate deploy runner.
        std::unique_ptr<DeployRuns::Queue> deployRuns;
        std::string deployConfigError;
        std::unique_ptr<OpenStackClient> openStackClient;
        std::unique_ptr<OpenShiftClient> openShiftClient;
        std::unique_ptr<ProxmoxClient> proxmoxClient;

        // --- Gail Trading Bridge Proxy Handlers ---
        // These proxy Gail's /v1/trading/* endpoints through the NMC server so the
        // dashboard and CLI can access trading data without direct Gail connectivity.
        std::string resolveGailBaseUrl() const;
        std::string resolveGailApiToken() const;
        bool fetchGailTradingPayload(
            const httplib::Params* queryParams,
            const std::string& gailPath,
            const std::string& method,
            const std::string& body,
            int& upstreamStatusOut,
            nlohmann::json& parsedPayloadOut,
            std::string& rawBodyOut,
            std::string& errorOut
        ) const;
        bool proxyGailTradingRequest(
            const httplib::Request& req,
            httplib::Response& res,
            const std::string& gailPath,
            const std::string& method,
            const std::string& body = ""
        );
        void handleGailTradingOverview(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingStatus(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingPortfolio(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingPositions(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingHistory(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingLogs(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingExchanges(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingCurrencies(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingGetConfig(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingSetConfig(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingPause(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingResume(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingOverride(const httplib::Request& req, httplib::Response& res);
        void handleGailTradingEvaluate(const httplib::Request& req, httplib::Response& res);
        void handleGailApiIssues(const httplib::Request& req, httplib::Response& res);
        void handleGailTrainerStatus(const httplib::Request& req, httplib::Response& res);
    };

} // namespace NMC::Server
