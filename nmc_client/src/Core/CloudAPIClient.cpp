#include "CloudAPIClient.h"
#include "httplib.h"
#include <iostream>
#include <nlohmann/json.hpp> // For JSON parsing and creation
#include <algorithm> // For std::find_if, std::remove_if
#include <cctype>
#include <chrono>
#include <cstddef>
#include <regex>
#include <fstream>   // For file operations (std::ifstream, std::ofstream)
#include <filesystem> // For creating directories (C++17)
#include <array>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <thread>

namespace {
    // Read environment variables without throwing or returning nullptrs.
    std::string getenvOrEmpty(const char* key) {
        const char* value = std::getenv(key);
        return value ? std::string(value) : std::string();
    }

    // Append positive integer query parameters while preserving existing query strings.
    void appendQueryInt(std::string& path, const std::string& key, int value) {
        if (value <= 0) {
            return;
        }
        path += (path.find('?') == std::string::npos) ? "?" : "&";
        path += key + "=" + std::to_string(value);
    }

    // Append string query parameters while preserving existing query strings.
    void appendQueryString(std::string& path, const std::string& key, const std::string& value) {
        if (value.empty()) {
            return;
        }
        path += (path.find('?') == std::string::npos) ? "?" : "&";
        path += key + "=" + value;
    }

    // Encode query values so provider scope strings cannot alter the request path.
    std::string encodeQueryValue(const std::string& value) {
        std::ostringstream encoded;
        encoded << std::uppercase << std::hex;
        for (const unsigned char ch : value) {
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
                encoded << static_cast<char>(ch);
            } else {
                encoded << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
            }
        }
        return encoded.str();
    }

    bool isValidGithubRunId(const std::string& value) {
        static const std::regex pattern(R"(^[0-9]{1,20}$)");
        return std::regex_match(value, pattern);
    }

    bool isValidGithubTaskId(const std::string& value) {
        static const std::regex pattern(
                R"(^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$)");
        return std::regex_match(value, pattern);
    }

    bool pathEntryExists(const std::filesystem::path& path, std::error_code& error) {
        const auto status = std::filesystem::symlink_status(path, error);
        if (error == std::errc::no_such_file_or_directory) {
            error.clear();
            return false;
        }
        return status.type() != std::filesystem::file_type::not_found;
    }

    void appendTraceySimulationQuery(std::string& path, const NMC::Core::TraceySimulationQuery& simulation) {
        appendQueryInt(path, "simulation_nodes", simulation.simulationNodes);
        appendQueryInt(path, "simulation_gpus", simulation.simulationGpus);
        appendQueryInt(path, "simulation_cores", simulation.simulationCores);
        appendQueryString(path, "simulation_strategy", simulation.simulationStrategy);
    }

    // Normalize heterogeneous cluster list payload shapes to a plain array.
    nlohmann::json extractClusterArray(const nlohmann::json& payload) {
        if (payload.is_array()) {
            return payload;
        }
        if (!payload.is_object()) {
            return nlohmann::json::array();
        }
        if (payload.contains("data") && payload["data"].is_array()) {
            return payload["data"];
        }
        if (payload.contains("clusters") && payload["clusters"].is_array()) {
            return payload["clusters"];
        }
        if (payload.contains("data") && payload["data"].is_object() &&
            payload["data"].contains("clusters") && payload["data"]["clusters"].is_array()) {
            return payload["data"]["clusters"];
        }
        return nlohmann::json::array();
    }

    // Fallback resolver for older servers that do not expose /<provider>/details routes.
    NMC::Models::CloudResponse resolveClusterDetailsFromList(const std::string& backendLabel,
                                                             const std::string& idOrName,
                                                             const NMC::Models::CloudResponse& listResponse) {
        if (!listResponse.success) {
            return listResponse;
        }

        const nlohmann::json clusters = extractClusterArray(listResponse.data);
        nlohmann::json selected = nullptr;
        for (const auto& cluster : clusters) {
            if (!cluster.is_object()) {
                continue;
            }
            const std::string name = cluster.value("name", "");
            const std::string id = cluster.value("id", cluster.value("cluster_id", cluster.value("uuid", "")));
            if (name == idOrName || id == idOrName) {
                selected = cluster;
                break;
            }
        }

        NMC::Models::CloudResponse fallback;
        if (selected.is_null()) {
            fallback.success = false;
            fallback.message = backendLabel + " cluster '" + idOrName + "' not found.";
            fallback.data = nlohmann::json::object();
            fallback.statusCode = 404;
            return fallback;
        }

        fallback.success = true;
        fallback.message = backendLabel + " cluster details retrieved.";
        fallback.data = selected;
        fallback.statusCode = 200;
        return fallback;
    }

    // Unwrap the server's standard {success,message,data} envelope when present.
    nlohmann::json unwrapEnvelopeData(const nlohmann::json& payload) {
        if (payload.is_object() && payload.contains("data")) {
            return payload["data"];
        }
        return payload;
    }

    void unwrapStandardEnvelopeResponse(NMC::Models::CloudResponse& response) {
        if (!response.data.is_object()) {
            return;
        }
        if (response.data.contains("message") && response.data["message"].is_string()) {
            response.message = response.data["message"].get<std::string>();
        }
        response.data = unwrapEnvelopeData(response.data);
    }
}

namespace NMC::Core {

    // Parse "http(s)://host:port/path" into host/port and rebuild a client instance.
    // Falls back to ctor host/port when endpoint parsing fails or omits a component.
    static bool initCliFromUrl(std::unique_ptr<httplib::Client>& cli,
                               const std::string& url,
                               const std::string& fallbackHost,
                               int fallbackPort)
    {
        // strip scheme
        std::string s = url;
        if (s.rfind("http://",0)==0)  s.erase(0,7);
        else if (s.rfind("https://",0)==0) s.erase(0,8);

        // drop any path
        auto slash = s.find('/');
        if (slash != std::string::npos) s.resize(slash);

        // split host:port
        auto colon = s.find(':');
        std::string host = s.substr(0, colon);
        int port = fallbackPort;
        if (colon != std::string::npos) {
            try {
                port = std::stoi(s.substr(colon + 1));
            } catch (const std::exception&) {
                port = fallbackPort;
            }
        }
        if (host.empty()) {
            host = fallbackHost;
        }

        cli = std::make_unique<httplib::Client>(host, port);
        cli->set_connection_timeout(5);
        cli->set_read_timeout(180);
        cli->set_write_timeout(180);
        return true;
    }

    // Constructor bootstrap sequence:
    // 1) load persisted local connections
    // 2) create fallback client from ctor host/port
    // 3) switch to persisted default connection endpoint when present
    // 4) apply auth headers from resolved token source
    CloudAPIClient::CloudAPIClient(const std::string& host, int port, const std::string& filePath)
            : host(host), port(port), configFilePath(filePath) {
        loadConnections(false);
        cli = std::make_unique<httplib::Client>(host, port);
        cli->set_connection_timeout(5);
        cli->set_read_timeout(180);
        cli->set_write_timeout(180);
        for (const auto& conn : connectionsConfig["connections"]) {
            if (conn["name"] == currentConnectionName) {
                // Assuming endpoint is a full URL like "http://192.168.1.72:8080"
                initCliFromUrl(cli, conn["endpoint"].get<std::string>(), host, port);
                break;
            }
        }
        applyAuthHeaders();
    }

// Destructor: Cleans up the httplib client.
    CloudAPIClient::~CloudAPIClient() {
        // std::unique_ptr automatically handles deletion, so nothing explicit needed here
        // connections are saved automatically on modification, so no need to save here.
    }


// Convert transport outcomes into the command-facing envelope.
// Non-JSON upstream responses are treated as failures to prevent silent corruption.
    Models::CloudResponse CloudAPIClient::processHttpResponse(httplib::Result& res, const std::string& successMessage) const {
        Models::CloudResponse apiResponse;
        if (res) {
            apiResponse.success = (res->status >= 200 && res->status < 300); // Any 2xx is success
            apiResponse.message = successMessage; // Default success message

            if (res->body.empty()) {
                apiResponse.data = nlohmann::json(); // Empty JSON object if no body
            } else {
                try {
                    apiResponse.data = nlohmann::json::parse(res->body);
                } catch (const nlohmann::json::parse_error& e) {
                // JSON decode failure is treated as a hard error for CLI safety.
                std::cerr << "JSON Parse Error for response body: " << e.what() << std::endl;
                apiResponse.success = false;
                apiResponse.message = "Failed to parse server response: " + std::string(e.what());
                    apiResponse.data = res->body; // Store raw body for debugging
                    return apiResponse;
                }
            }

            if (!apiResponse.success) {
                // If server returned an error status (e.g., 400, 404, 500)
                if (apiResponse.data.contains("message")) {
                    apiResponse.message = apiResponse.data["message"].get<std::string>();
                } else {
                    apiResponse.message = "Server responded with status " + std::to_string(res->status);
                }
            }
        } else {
            // HTTP request itself failed (e.g., connection error, timeout)
            apiResponse.success = false;
            apiResponse.message = "API Call Failed: " + httplib::to_string(res.error());
            apiResponse.data = nlohmann::json();
        }
        return apiResponse;
    }

    // Overload used by local-only operations where payload is generated client-side.
    Models::CloudResponse CloudAPIClient::processHttpResponse(httplib::Result& res, const std::string& successMessage, const nlohmann::json& dataPayload) const {
        Models::CloudResponse apiResponse;
        apiResponse.success = true; // Assume success for local data processing, errors handled by message
        apiResponse.message = successMessage;
        apiResponse.data = dataPayload;
        // If the original 'res' was not successful, propagate that status if applicable,
        // but for locally generated data, 'success' typically comes from the logic, not HTTP status.
        if (res && (res->status < 200 || res->status >= 300)) {
            apiResponse.success = false;
            apiResponse.message = "Operation completed with warnings: " + successMessage + " (HTTP Status: " + std::to_string(res->status) + ")";
            if (res->body.empty()) {
                apiResponse.data = nlohmann::json(); // Empty JSON object if no body
            } else {
                try {
                    apiResponse.data = nlohmann::json::parse(res->body); // Still try to parse the actual response body for more info
                } catch (const nlohmann::json::parse_error& e) {
                    apiResponse.data = res->body;
                }
            }
        } else if (!res) {
            apiResponse.success = false; // The original res was an error
            apiResponse.message = "Operation failed: " + successMessage + " (HTTP error: " + httplib::to_string(res.error()) + ")";
        }

        return apiResponse;
    }


// --- Bucket Operations ---

    Models::CloudResponse CloudAPIClient::createBucket(const std::string& name, const std::string& location, const std::string& type) {
        nlohmann::json request_body;
        request_body["name"] = name;
        request_body["location"] = location;
        request_body["type"] = type;

        auto res = cli->Post("/bucket/create", request_body.dump(), "application/json");
        return processHttpResponse(res, "Bucket '" + name + "' created successfully.");
    }

    Models::CloudResponse CloudAPIClient::deleteBucket(const std::string& name) {
        auto res = cli->Delete("/bucket/delete/" + name);
        return processHttpResponse(res, "Bucket '" + name + "' deleted successfully.");
    }

    Models::CloudResponse CloudAPIClient::getBucket(const std::string& name) {
        auto res = cli->Get("/bucket/get/" + name);
        return processHttpResponse(res, "Bucket details retrieved.");
    }

    Models::CloudResponse CloudAPIClient::listBuckets(const std::string& filterName) {
        std::string path = "/bucket/list";
        if (!filterName.empty()) {
            path += "?filter-name=" + filterName;
        }
        auto res = cli->Get(path);
        return processHttpResponse(res, "Buckets listed successfully.");
    }

    Models::CloudResponse CloudAPIClient::listBucketLocations() {
        auto res = cli->Get("/bucket/list-locations");
        return processHttpResponse(res, "Bucket locations listed.");
    }

    Models::CloudResponse CloudAPIClient::listBucketTypes() {
        auto res = cli->Get("/bucket/list-types");
        return processHttpResponse(res, "Bucket types listed.");
    }

    Models::CloudResponse CloudAPIClient::resetBucketKey(const std::string& name) {
        auto res = cli->Post("/bucket/reset-key/" + name);
        return processHttpResponse(res, "Bucket access credentials for '" + name + "' reset successfully.");
    }

// --- K8s Operations ---
    Models::CloudResponse CloudAPIClient::createK8sCluster(const std::string& name, const std::string& region) {
        nlohmann::json request_body;
        request_body["name"] = name;
        request_body["region"] = region;

        auto res = cli->Post("/k8s/create", request_body.dump(), "application/json");
        return processHttpResponse(res, "K8s cluster '" + name + "' created successfully.");
    }

    Models::CloudResponse CloudAPIClient::deleteK8sCluster(const std::string& id) {
        auto res = cli->Delete("/k8s/delete/" + id);
        return processHttpResponse(res, "K8s cluster '" + id + "' deleted successfully.");
    }

    Models::CloudResponse CloudAPIClient::getK8sCluster(const std::string& id) {
        auto res = cli->Get("/k8s/details/" + id);
        auto apiResponse = processHttpResponse(res, "K8s cluster details retrieved.");
        if (apiResponse.success || (res && res->status != 404)) {
            return apiResponse;
        }

        // Backward compatibility for older servers that do not expose /k8s/details.
        auto fallbackRes = cli->Get("/k8s/get/" + id);
        return processHttpResponse(fallbackRes, "K8s cluster details retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getKubeConfig(const std::string& id) {
        auto res = cli->Get("/k8s/get-config/" + id);
        return processHttpResponse(res, "KubeConfig retrieved.");
    }

    Models::CloudResponse CloudAPIClient::listK8sClusters(const std::string& filterName) {
        std::string path = "/k8s/list";
        if (!filterName.empty()) {
            path += "?filter-name=" + filterName;
        }
        // 1) do the call
        auto raw = cli->Get(path);
        auto apiResp = processHttpResponse(raw, "K8s clusters listed.");

        // 2) extract the array
        nlohmann::json clusters = nlohmann::json::array();
        if (apiResp.success) {
            // success case: may be old shape or new envelope
            if (apiResp.data.contains("clusters") && apiResp.data["clusters"].is_array()) {
                clusters = apiResp.data["clusters"];
            }
            else if (apiResp.data.contains("data")
                && apiResp.data["data"].contains("clusters")
                && apiResp.data["data"]["clusters"].is_array()) {
                    clusters = apiResp.data["data"]["clusters"];
                }
        } else {
            // even on failure we might still have data.data.clusters
            if (apiResp.data.contains("data")
                && apiResp.data["data"].contains("clusters")
                && apiResp.data["data"]["clusters"].is_array()) {
                    clusters = apiResp.data["data"]["clusters"];
            }
        }

        // 3) overwrite .data so everyone downstream just sees an array
        apiResp.data = std::move(clusters);
        // Failure: still return a consistent array payload for callers.
        return apiResp;
    }

    Models::CloudResponse CloudAPIClient::listK8sLocations(const std::string& filterSku) {
        // The server-side listK8sLocations does not use filterSku, but keeping it for now
        // for API consistency if the server API might evolve to use it.
        std::string path = "/k8s/list-locations";
        // if (!filterSku.empty()) {
        //     path += "?filter-sku=" + filterSku; // Server's current implementation doesn't use this
        // }
        auto res = cli->Get(path);
        return processHttpResponse(res, "K8s locations listed.");
    }

    Models::CloudResponse CloudAPIClient::getK8sHealth() {
        auto res = cli->Get("/k8s/healthz");
        return processHttpResponse(res, "K8s health status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getK8sNodeResources(const std::string& nodeName) {
        if (nodeName.empty() || nodeName.size() > 253) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "A valid Kubernetes node name is required.";
            response.statusCode = 400;
            return response;
        }
        const std::string path = "/k8s/node-resources?node=" + encodeQueryValue(nodeName);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Kubernetes node resources retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getK8sWorkloadLogs(
            const std::string& namespaceName,
            const std::string& deploymentName,
            int sinceSeconds,
            int tailLines,
            bool previous,
            const std::string& containerName,
            bool initContainer
    ) {
        const auto isDnsLabel = [](const std::string& value) {
            return !value.empty() && value.size() <= 63 && value.front() != '-' && value.back() != '-'
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                    });
        };
        if (!isDnsLabel(namespaceName) || !isDnsLabel(deploymentName)
            || (!containerName.empty() && !isDnsLabel(containerName))
            || (initContainer && containerName.empty())
            || sinceSeconds < 1 || sinceSeconds > 86400 || tailLines < 1 || tailLines > 2000) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "namespace/deployment/container must be Kubernetes DNS labels; init-container requires a container name; since-seconds must be 1-86400 and tail-lines 1-2000.";
            response.statusCode = 400;
            return response;
        }
        std::string path = "/k8s/workload/logs?namespace=" + encodeQueryValue(namespaceName)
                + "&deployment=" + encodeQueryValue(deploymentName)
                + "&since_seconds=" + std::to_string(sinceSeconds)
                + "&tail_lines=" + std::to_string(tailLines)
                + "&previous=" + (previous ? "true" : "false");
        if (!containerName.empty()) {
            path += "&container=" + encodeQueryValue(containerName);
        }
        if (initContainer) {
            path += "&init_container=true";
        }
        auto res = cli->Get(path);
        return processHttpResponse(res, "Bounded Kubernetes workload logs retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getPlatformProducts() {
        auto response = cli->Get("/platform/products");
        // Compatible read-only servers may expose the public metadata as an
        // existing docs asset while preserving their reviewed native runtime.
        if (response && response->status == 404) {
            auto legacy = cli->Get("/services/health/monitoring/public/products.json");
            if (legacy && legacy->status == 200) {
                try {
                    const auto data = nlohmann::json::parse(legacy->body);
                    if (data.value("schema_version", 0) == 1 && data.contains("products") && data["products"].is_array()) {
                        // Match the native server envelope consumed by the
                        // other CloudAPIClient methods and JSON CLI output.
                        return {true, "Declared product catalogue retrieved; runtime qualification is separate.",
                                {{"success", true}, {"data", data}}, 200};
                    }
                    return {false, "Product catalogue has an unsupported schema.", nullptr, 502};
                } catch (const nlohmann::json::exception&) {
                    return {false, "Product catalogue is malformed.", nullptr, 502};
                }
            }
            return processHttpResponse(legacy, "Product catalogue retrieved.");
        }
        return processHttpResponse(response, "Product catalogue retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getRefinerDeploymentStatus(
            const std::string& namespaceName,
            const std::string& deploymentName
    ) {
        std::string path = "/k8s/refiner/status";
        bool hasQuery = false;
        if (!namespaceName.empty()) {
            path += "?namespace=" + namespaceName;
            hasQuery = true;
        }
        if (!deploymentName.empty()) {
            path += hasQuery ? "&" : "?";
            path += "deployment=" + deploymentName;
        }
        auto res = cli->Get(path);
        return processHttpResponse(res, "Refiner deployment status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::scaleRefinerDeployment(
            int replicas,
            const std::string& namespaceName,
            const std::string& deploymentName
    ) {
        nlohmann::json requestBody;
        requestBody["replicas"] = replicas;
        if (!namespaceName.empty()) {
            requestBody["namespace"] = namespaceName;
        }
        if (!deploymentName.empty()) {
            requestBody["deployment"] = deploymentName;
        }
        auto res = cli->Post("/k8s/refiner/scale", requestBody.dump(), "application/json");
        return processHttpResponse(res, "Refiner deployment scaling requested.");
    }

    Models::CloudResponse CloudAPIClient::restartDeployment(
            const std::string& clusterId,
            const std::string& namespaceName,
            const std::string& deploymentName,
            const std::string& requestId
    ) {
        const auto safeLabel = [](const std::string& value) {
            return !value.empty() && value.size() <= 63
                    && value.front() != '-' && value.back() != '-'
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                    });
        };
        const bool validRequestId = requestId.size() >= 8 && requestId.size() <= 128
                && std::all_of(requestId.begin(), requestId.end(), [](unsigned char ch) {
                    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                           || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
                });
        if (!safeLabel(clusterId) || !safeLabel(namespaceName) || !safeLabel(deploymentName) || !validRequestId) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "cluster_id, namespace and deployment must be DNS labels; request_id must be 8-128 safe ASCII characters.";
            response.statusCode = 400;
            return response;
        }
        nlohmann::json requestBody = {
                {"cluster_id", clusterId},
                {"namespace", namespaceName},
                {"deployment", deploymentName},
                {"request_id", requestId}
        };
        auto res = cli->Post("/k8s/deployment/restart", requestBody.dump(), "application/json");
        return processHttpResponse(res, "Deployment rollout restart requested.");
    }

    Models::CloudResponse CloudAPIClient::getDeploymentRecoveryStatus(
            const std::string& clusterId,
            const std::string& namespaceName,
            const std::string& deploymentName
    ) {
        const auto safeLabel = [](const std::string& value) {
            return !value.empty() && value.size() <= 63
                    && value.front() != '-' && value.back() != '-'
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                    });
        };
        if (!safeLabel(clusterId) || !safeLabel(namespaceName) || !safeLabel(deploymentName)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "cluster_id, namespace and deployment must be valid Kubernetes DNS labels.";
            response.statusCode = 400;
            return response;
        }
        std::string path = "/k8s/deployment/recovery-status";
        appendQueryString(path, "cluster_id", clusterId);
        appendQueryString(path, "namespace", namespaceName);
        appendQueryString(path, "deployment", deploymentName);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Deployment recovery preflight retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getK8sDeploymentStatus(
            const std::string& clusterId,
            const std::string& namespaceName,
            const std::string& deploymentName
    ) {
        const auto safeLabel = [](const std::string& value) {
            return !value.empty() && value.size() <= 63
                    && value.front() != '-' && value.back() != '-'
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                    });
        };
        if (!safeLabel(clusterId) || !safeLabel(namespaceName) || !safeLabel(deploymentName)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "cluster_id, namespace and deployment must be valid Kubernetes DNS labels.";
            response.statusCode = 400;
            return response;
        }
        std::string path = "/k8s/deployment/status";
        appendQueryString(path, "cluster_id", encodeQueryValue(clusterId));
        appendQueryString(path, "namespace", encodeQueryValue(namespaceName));
        appendQueryString(path, "deployment", encodeQueryValue(deploymentName));
        auto res = cli->Get(path);
        return processHttpResponse(res, "Continuum Deployment status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getK8sDeploymentEvents(const std::string &clusterId,
                                                                 const std::string &namespaceName,
                                                                 const std::string &deploymentName, int maxEvents) {
        const auto safeLabel = [](const std::string &value) {
            return !value.empty() && value.size() <= 63 && value.front() != '-' && value.back() != '-' &&
                   std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                       return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                   });
        };
        if (!safeLabel(clusterId) || !safeLabel(namespaceName) || !safeLabel(deploymentName)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "cluster_id, namespace and deployment must be valid Kubernetes DNS labels.";
            response.statusCode = 400;
            return response;
        }
        if (maxEvents < 1 || maxEvents > 100) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "max_events must be between 1 and 100.";
            response.statusCode = 400;
            return response;
        }
        std::string path = "/k8s/deployment/events";
        appendQueryString(path, "cluster_id", encodeQueryValue(clusterId));
        appendQueryString(path, "namespace", encodeQueryValue(namespaceName));
        appendQueryString(path, "deployment", encodeQueryValue(deploymentName));
        appendQueryString(path, "max_events", std::to_string(maxEvents));
        auto res = cli->Get(path);
        return processHttpResponse(res, "Continuum Deployment Events retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getK8sStatefulSetStatus(
            const std::string& clusterId,
            const std::string& namespaceName,
            const std::string& statefulSetName
    ) {
        const auto safeLabel = [](const std::string& value) {
            return !value.empty() && value.size() <= 63
                    && value.front() != '-' && value.back() != '-'
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                    });
        };
        if (!safeLabel(clusterId) || !safeLabel(namespaceName) || !safeLabel(statefulSetName)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "cluster_id, namespace and StatefulSet must be valid Kubernetes DNS labels.";
            response.statusCode = 400;
            return response;
        }
        std::string path = "/k8s/statefulset/status";
        appendQueryString(path, "cluster_id", encodeQueryValue(clusterId));
        appendQueryString(path, "namespace", encodeQueryValue(namespaceName));
        appendQueryString(path, "statefulset", encodeQueryValue(statefulSetName));
        auto res = cli->Get(path);
        auto apiResponse = processHttpResponse(res, "Continuum StatefulSet status retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::rolloutK8sDeploymentImage(
            const std::string& clusterId,
            const std::string& namespaceName,
            const std::string& deploymentName,
            const std::string& containerName,
            const std::string& image,
            const std::string& expectedImage,
            const std::string& requestId,
            const std::string& changeId
    ) {
        const auto safeLabel = [](const std::string& value) {
            return !value.empty() && value.size() <= 63
                    && value.front() != '-' && value.back() != '-'
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                    });
        };
        const auto safeIdentifier = [](const std::string& value) {
            return value.size() >= 8 && value.size() <= 128
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                                || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
                    });
        };
        const auto safeImage = [](const std::string& value) {
            static const std::regex pattern(
                    R"(^ghcr\.io/neuralmimicry/[a-z0-9]+(?:[._-][a-z0-9]+)*(?:/[a-z0-9]+(?:[._-][a-z0-9]+)*)*@sha256:[a-f0-9]{64}$)");
            return value.size() <= 255 && std::regex_match(value, pattern);
        };
        const auto printable = [](const std::string& value) {
            return !value.empty() && value.size() <= 512
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return std::isspace(ch) == 0 && std::iscntrl(ch) == 0;
                    });
        };
        if (!safeLabel(clusterId) || !safeLabel(namespaceName) || !safeLabel(deploymentName)
                || !safeLabel(containerName) || !safeImage(image) || !printable(expectedImage)
                || !safeIdentifier(requestId) || !safeIdentifier(changeId)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "Rollout requires valid Kubernetes names, bounded identifiers, an expected image and an immutable NeuralMimicry GHCR digest.";
            response.statusCode = 400;
            return response;
        }
        nlohmann::json requestBody = {
                {"cluster_id", clusterId},
                {"namespace", namespaceName},
                {"deployment", deploymentName},
                {"container", containerName},
                {"image", image},
                {"expected_image", expectedImage},
                {"request_id", requestId},
                {"change_id", changeId}
        };
        auto res = cli->Post("/k8s/deployment/image-rollout", requestBody.dump(), "application/json");
        return processHttpResponse(res, "Continuum Deployment image rollout accepted.");
    }

    Models::CloudResponse CloudAPIClient::configureOctoBot(
        const std::string &clusterId, const std::string &requestId,
        const std::string &expectedRequestId, const std::string &changeId,
        bool liveExecution, bool serviceIntegrationsEnabled) {
      const auto safeLabel = [](const std::string &value) {
        return !value.empty() && value.size() <= 63 && value.front() != '-' &&
               value.back() != '-' &&
               std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                 return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                        ch == '-';
               });
      };
      const auto safeIdentifier = [](const std::string &value) {
        return value.size() >= 8 && value.size() <= 128 &&
               std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                 return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
                        ch == '-';
               });
      };
      if (!safeLabel(clusterId) || !safeIdentifier(requestId) ||
          (!expectedRequestId.empty() && !safeIdentifier(expectedRequestId)) ||
          !safeIdentifier(changeId)) {
        Models::CloudResponse response;
        response.success = false;
        response.message = "OctoBot configuration requires a valid cluster id "
                           "and bounded request/change identifiers.";
        response.statusCode = 400;
        return response;
      }
      nlohmann::json requestBody = {
          {"cluster_id", clusterId},
          {"namespace", "octobot"},
          {"deployment", "octobot"},
          {"request_id", requestId},
          {"expected_request_id", expectedRequestId},
          {"change_id", changeId},
          {"live_execution", liveExecution},
          {"service_integrations_enabled", serviceIntegrationsEnabled}};
      auto res = cli->Post("/k8s/octobot/configuration", requestBody.dump(),
                           "application/json");
      return processHttpResponse(res,
                                 "Continuum OctoBot configuration accepted.");
    }

    Models::CloudResponse CloudAPIClient::configureAarnnFpvStorage(
        const std::string& clusterId, const std::string& deployment,
        const std::string& expectedImage, const std::string& image, const std::string& requestId,
        const std::string& changeId) {
        static const std::regex identifier(R"(^[A-Za-z0-9][A-Za-z0-9._-]{7,127}$)");
        static const std::regex pinnedImage(R"(^ghcr\.io/neuralmimicry/aarnn_rust@sha256:[a-f0-9]{64}$)");
        if (clusterId.empty() || clusterId.size() > 63 ||
            (deployment != "aarnn-web-ui" && deployment != "aarnn-fpv-workers") ||
            expectedImage.empty() || expectedImage.size() > 512 ||
            expectedImage.find_first_of(" \t\r\n") != std::string::npos ||
            !std::regex_match(image, pinnedImage) || !std::regex_match(requestId, identifier) || !std::regex_match(changeId, identifier)) {
            Models::CloudResponse response;
            response.success = false;
            response.statusCode = 400;
            response.message = "FPV storage repair requires an allowed AARNN Deployment, expected image and bounded identifiers.";
            return response;
        }
        nlohmann::json body = {{"cluster_id", clusterId}, {"deployment", deployment},
            {"expected_image", expectedImage}, {"image", image}, {"request_id", requestId}, {"change_id", changeId}};
        auto res = cli->Post("/k8s/aarnn/fpv-storage", body.dump(), "application/json");
        return processHttpResponse(res, "Continuum FPV storage reconciliation accepted.");
    }

    Models::CloudResponse CloudAPIClient::getRecoveryHistory() {
        auto res = cli->Get("/devices/recovery-history");
        return processHttpResponse(res, "Bounded warm-restart recovery history retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getDeviceInventory() {
        auto res = cli->Get("/devices/inventory");
        return processHttpResponse(res, "Device inventory retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getDhcpObservations() {
        auto res = cli->Get("/devices/dhcp");
        return processHttpResponse(res, "Read-only DHCP lease and option observations retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getHomeAssistantDevices() {
        auto res = cli->Get("/devices/home-assistant");
        return processHttpResponse(res, "Home Assistant device information retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getHomeAssistantReconciliation() {
        auto res = cli->Get("/devices/home-assistant/reconciliation");
        return processHttpResponse(res, "Home Assistant device mappings reconciled against the verified inventory.");
    }

    Models::CloudResponse CloudAPIClient::getControllerDiagnostics(const std::string& controllerId) {
        const auto safeIdentifier = [](const std::string& value) {
            return !value.empty() && value.size() <= 128
                    && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                               || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == ':' || ch == '-';
                    });
        };
        if (!safeIdentifier(controllerId)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "controller id must be a safe inventory identifier.";
            response.statusCode = 400;
            return response;
        }
        std::string path = "/devices/controllers/diagnostics";
        appendQueryString(path, "controller_id", controllerId);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Controller diagnostics retrieved.");
    }

    Models::CloudResponse CloudAPIClient::configureControllerEventSubscription(const nlohmann::json& request) {
        auto res = cli->Post("/devices/controllers/event-subscriptions", request.dump(), "application/json");
        return processHttpResponse(res, "Controller event subscription reconciled.");
    }

    Models::CloudResponse CloudAPIClient::executeControllerAction(const nlohmann::json& request) {
        auto res = cli->Post("/devices/controllers/actions", request.dump(), "application/json");
        return processHttpResponse(res, "Controller action submitted.");
    }

    Models::CloudResponse CloudAPIClient::listHostMaintenance() {
        auto res = cli->Get("/hosts/maintenance");
        return processHttpResponse(res, "Host maintenance overview retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getHostMaintenanceStatus(const std::string& hostId) {
        std::string path = "/hosts/maintenance/status";
        appendQueryString(path, "host_id", hostId);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Host maintenance status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::startHostMaintenance(const nlohmann::json& request) {
        auto res = cli->Post("/hosts/maintenance/start", request.dump(), "application/json");
        return processHttpResponse(res, "Host maintenance request submitted.");
    }

    Models::CloudResponse CloudAPIClient::abortHostMaintenance(const nlohmann::json& request) {
        auto res = cli->Post("/hosts/maintenance/abort", request.dump(), "application/json");
        return processHttpResponse(res, "Host maintenance abort submitted.");
    }

    Models::CloudResponse CloudAPIClient::resumeHostMaintenance(const nlohmann::json& request) {
        auto res = cli->Post("/hosts/maintenance/resume", request.dump(), "application/json");
        return processHttpResponse(res, "Host maintenance resume submitted.");
    }

    Models::CloudResponse CloudAPIClient::resumeK8sCluster(const std::string& id) {
        auto res = cli->Post("/k8s/resume/" + id, "", "application/json"); // Empty body for POST
        return processHttpResponse(res, "K8s cluster '" + id + "' resumed.");
    }

    Models::CloudResponse CloudAPIClient::suspendK8sCluster(const std::string& id) {
        auto res = cli->Post("/k8s/suspend/" + id, "", "application/json"); // Empty body for POST
        return processHttpResponse(res, "K8s cluster '" + id + "' suspended.");
    }

// --- VCluster Operations ---
    Models::CloudResponse CloudAPIClient::createVCluster(
        const std::string& name,
        const std::string& vclusterNamespace,
        const nlohmann::json& advancedConfig) {
        if (!advancedConfig.is_object()) {
            Models::CloudResponse response{};
            response.success = false;
            response.message = "VCluster advanced configuration must be a JSON object.";
            response.statusCode = 400;
            return response;
        }
        nlohmann::json request_body;
        request_body["name"] = name;
        if (!vclusterNamespace.empty()) {
            request_body["namespace"] = vclusterNamespace;
        }
        if (!advancedConfig.empty()) {
            request_body["config"] = advancedConfig;
        }
        auto res = cli->Post("/vcluster/create", request_body.dump(), "application/json");
        return processHttpResponse(res, "VCluster '" + name + "' created.");
    }

    Models::CloudResponse CloudAPIClient::deleteVCluster(const std::string& id) {
        auto res = cli->Delete("/vcluster/delete/" + id);
        return processHttpResponse(res, "VCluster '" + id + "' deleted.");
    }

    Models::CloudResponse CloudAPIClient::getVCluster(const std::string& id) {
        auto res = cli->Get("/vcluster/get/" + id);
        return processHttpResponse(res, "VCluster '" + id + "' retrieved.");
    }

    Models::CloudResponse CloudAPIClient::listVClusters(const std::string& filterName) {
        std::string endpoint = "/vcluster/list";
        if (!filterName.empty()) {
            endpoint += "?filter-name=" + filterName;
        }
        auto res = cli->Get(endpoint);
        return processHttpResponse(res, "VClusters listed.");
    }

    Models::CloudResponse CloudAPIClient::getVClusterKubeConfig(const std::string& id) {
        auto res = cli->Get("/vcluster/get-config/" + id);
        return processHttpResponse(res, "VCluster kubeconfig for '" + id + "' retrieved.");
    }

// --- VCluster Lifecycle Operations ---
    Models::CloudResponse CloudAPIClient::pauseVCluster(const std::string& id) {
        auto res = cli->Post("/vcluster/pause/" + id, "", "application/json");
        return processHttpResponse(res, "VCluster '" + id + "' paused.");
    }

    Models::CloudResponse CloudAPIClient::resumeVCluster(const std::string& id) {
        auto res = cli->Post("/vcluster/resume/" + id, "", "application/json");
        return processHttpResponse(res, "VCluster '" + id + "' resumed.");
    }

    Models::CloudResponse CloudAPIClient::backupVCluster(const std::string& id, const std::string& backupName) {
        nlohmann::json request_body;
        if (!backupName.empty()) {
            request_body["backup_name"] = backupName;
        }
        auto res = cli->Post("/vcluster/backup/" + id, request_body.dump(), "application/json");
        return processHttpResponse(res, "VCluster '" + id + "' backed up.");
    }

    Models::CloudResponse CloudAPIClient::restoreVCluster(const std::string& backupName, const std::string& targetName) {
        nlohmann::json request_body;
        request_body["backup_name"] = backupName;
        if (!targetName.empty()) {
            request_body["target_name"] = targetName;
        }
        auto res = cli->Post("/vcluster/restore", request_body.dump(), "application/json");
        return processHttpResponse(res, "VCluster restored from backup '" + backupName + "'.");
    }

    Models::CloudResponse CloudAPIClient::upgradeVCluster(const std::string& id, const std::string& newVersion) {
        nlohmann::json request_body;
        request_body["new_version"] = newVersion;
        auto res = cli->Post("/vcluster/upgrade/" + id, request_body.dump(), "application/json");
        return processHttpResponse(res, "VCluster '" + id + "' upgraded to version '" + newVersion + "'.");
    }

// --- VCluster Configuration Operations ---
    Models::CloudResponse CloudAPIClient::getVClusterConfig(const std::string& id) {
        auto res = cli->Get("/vcluster/config/" + id);
        return processHttpResponse(res, "VCluster configuration for '" + id + "' retrieved.");
    }

    Models::CloudResponse CloudAPIClient::updateVClusterConfig(const std::string& id, const nlohmann::json& config) {
        auto res = cli->Put("/vcluster/config/" + id, config.dump(), "application/json");
        return processHttpResponse(res, "VCluster configuration for '" + id + "' updated.");
    }

// --- VCluster Monitoring Operations ---
    Models::CloudResponse CloudAPIClient::getVClusterMetrics(const std::string& id) {
        auto res = cli->Get("/vcluster/metrics/" + id);
        return processHttpResponse(res, "VCluster metrics for '" + id + "' retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getVClusterHealth(const std::string& id) {
        auto res = cli->Get("/vcluster/health/" + id);
        return processHttpResponse(res, "VCluster health for '" + id + "' retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getVClusterResources(const std::string& id) {
        auto res = cli->Get("/vcluster/resources/" + id);
        return processHttpResponse(res, "VCluster resources for '" + id + "' retrieved.");
    }

// --- Model Operations ---
    Models::CloudResponse CloudAPIClient::uploadModel(const std::string& filePath, const std::string& sku, const std::string& registryName, const std::string& tag) {
        nlohmann::json request_body;
        request_body["filePath"] = filePath;
        request_body["sku"] = sku;
        request_body["registryName"] = registryName;
        request_body["tag"] = tag;

        auto res = cli->Post("/model/upload", request_body.dump(), "application/json");
        return processHttpResponse(res, "Model uploaded successfully.");
    }

// --- SSH Key Operations ---
    Models::CloudResponse CloudAPIClient::createSSHKey(const std::string& name, const std::string& publicKey, const std::string& description) {
        nlohmann::json request_body;
        request_body["name"] = name;
        request_body["publicKey"] = publicKey;
        request_body["description"] = description;

        auto res = cli->Post("/ssh/create", request_body.dump(), "application/json");
        return processHttpResponse(res, "SSH key '" + name + "' created successfully.");
    }

    Models::CloudResponse CloudAPIClient::deleteSSHKey(const std::string& id) {
        auto res = cli->Delete("/ssh/delete/" + id);
        return processHttpResponse(res, "SSH key '" + id + "' deleted successfully.");
    }

    Models::CloudResponse CloudAPIClient::listSSHKeys(const std::string& filterName) {
        std::string path = "/ssh/list";
        if (!filterName.empty()) {
            path += "?filter-name=" + filterName;
        }
        auto res = cli->Get(path);
        return processHttpResponse(res, "SSH keys listed.");
    }

    Models::CloudResponse CloudAPIClient::getSSHKey(const std::string& id) {
        auto res = cli->Get("/ssh/get/" + id);
        return processHttpResponse(res, "SSH key details retrieved.");
    }

// --- VM Operations ---
    Models::CloudResponse CloudAPIClient::createVM(const std::string& name, const std::string& sku, const std::string& region, const std::string& osImage, const std::string& publicKeyId, const std::string& initScript) {
        nlohmann::json request_body;
        request_body["name"] = name;
        request_body["sku"] = sku;
        request_body["region"] = region;
        request_body["osImage"] = osImage;
        request_body["publicKeyId"] = publicKeyId;
        request_body["initScript"] = initScript;

        auto res = cli->Post("/vm/create", request_body.dump(), "application/json");
        return processHttpResponse(res, "VM '" + name + "' created successfully.");
    }

    Models::CloudResponse CloudAPIClient::deleteVM(const std::string& id) {
        auto res = cli->Delete("/vm/delete/" + id);
        return processHttpResponse(res, "VM '" + id + "' deleted successfully.");
    }

    Models::CloudResponse CloudAPIClient::getVM(const std::string& id) {
        auto res = cli->Get("/vm/get/" + id);
        return processHttpResponse(res, "VM details retrieved.");
    }

    Models::CloudResponse CloudAPIClient::listVMs(const std::string& filterName) {
        std::string path = "/vm/list";
        if (!filterName.empty()) {
            path += "?filter-name=" + filterName;
        }
        auto res = cli->Get(path);
        return processHttpResponse(res, "VMs listed.");
    }

    Models::CloudResponse CloudAPIClient::listVMLocations(const std::string& filterSku) {
        // The server-side listVMLocations does not use filterSku, but keeping it for API consistency
        std::string path = "/vm/list-locations";
        // if (!filterSku.empty()) {
        //     path += "?filter-sku=" + filterSku; // Server's current implementation doesn't use this
        // }
        auto res = cli->Get(path);
        return processHttpResponse(res, "VM locations listed.");
    }

    Models::CloudResponse CloudAPIClient::listVMOSImages(const std::string& filterSku) {
        std::string path = "/vm/list-os"; // Corrected path to match server
        if (!filterSku.empty()) {
            path += "?filter-sku=" + filterSku;
        }
        auto res = cli->Get(path);
        return processHttpResponse(res, "VM OS images listed.");
    }

    Models::CloudResponse CloudAPIClient::listVMSKUs(const std::string& filterSku) {
        std::string path = "/vm/list-sku"; // Corrected path to match server
        if (!filterSku.empty()) {
            path += "?filter-sku=" + filterSku;
        }
        auto res = cli->Get(path);
        return processHttpResponse(res, "VM SKUs listed.");
    }

    Models::CloudResponse CloudAPIClient::restartVM(const std::string& id) {
        auto res = cli->Post("/vm/restart/" + id, "", "application/json");
        return processHttpResponse(res, "VM '" + id + "' restarted successfully.");
    }

    Models::CloudResponse CloudAPIClient::resumeVM(const std::string& id) {
        auto res = cli->Post("/vm/resume/" + id, "", "application/json");
        return processHttpResponse(res, "VM '" + id + "' resumed successfully.");
    }

    Models::CloudResponse CloudAPIClient::suspendVM(const std::string& id) {
        auto res = cli->Post("/vm/suspend/" + id, "", "application/json");
        return processHttpResponse(res, "VM '" + id + "' suspended successfully.");
    }

    Models::CloudResponse CloudAPIClient::getProviderComputeStatus() {
        auto res = cli->Get("/providers/compute");
        return processHttpResponse(res, "Provider compute adapter status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::listProviderInstances(const std::string& provider,
                                                                const std::string& scope,
                                                                const std::string& region) {
        std::string path = "/providers/compute/instances?provider=" + encodeQueryValue(provider) +
                           "&scope=" + encodeQueryValue(scope);
        if (!region.empty()) path += "&region=" + encodeQueryValue(region);
        auto res = cli->Get(path);
        return waitForProviderComputeJob(res, "Live provider compute inventory retrieved.");
    }

    Models::CloudResponse CloudAPIClient::createProviderInstance(const nlohmann::json& request) {
        auto res = cli->Post("/providers/compute/instances/create", request.dump(), "application/json");
        return waitForProviderComputeJob(res, "Provider instance creation completed.");
    }

    Models::CloudResponse CloudAPIClient::actOnProviderInstance(const nlohmann::json& request) {
        auto res = cli->Post("/providers/compute/instances/action", request.dump(), "application/json");
        return waitForProviderComputeJob(res, "Provider instance action completed.");
    }

    Models::CloudResponse CloudAPIClient::getProviderComputeJob(const std::string& jobId) {
        if (jobId.size() != 32 || !std::all_of(jobId.begin(), jobId.end(), [](unsigned char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            })) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "Provider job ID must be a 32-character lowercase hexadecimal identifier.";
            response.data = nlohmann::json::object();
            response.statusCode = 400;
            return response;
        }
        auto res = cli->Get("/providers/compute/jobs/" + jobId);
        Models::CloudResponse response = processHttpResponse(res, "Provider job status retrieved.");
        if (!response.success) return response;
        if (!response.data.is_object()) {
            response.success = false;
            response.message = "Provider job status returned an invalid response envelope.";
            response.statusCode = 502;
            return response;
        }
        const auto job = response.data.find("data");
        if (job == response.data.end() || !job->is_object()) {
            response.success = false;
            response.message = "Provider job status did not contain a job object.";
            response.statusCode = 502;
            return response;
        }
        response.data = *job;
        return response;
    }

    Models::CloudResponse CloudAPIClient::waitForProviderComputeJob(httplib::Result& submission,
                                                                    const std::string& successMessage) const {
        if (!submission || submission->status != 202) {
            return processHttpResponse(submission, successMessage);
        }

        const auto stringField = [](const nlohmann::json& object, const char* name,
                                    const std::string& fallback = std::string{}) {
            if (!object.is_object()) return fallback;
            const auto found = object.find(name);
            return found != object.end() && found->is_string() ? found->get<std::string>() : fallback;
        };

        nlohmann::json accepted;
        try {
            accepted = nlohmann::json::parse(submission->body);
        } catch (const nlohmann::json::exception&) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "The provider job submission returned malformed JSON.";
            response.data = submission->body;
            response.statusCode = 502;
            return response;
        }
        const nlohmann::json acceptedData = accepted.is_object()
                ? accepted.value("data", nlohmann::json::object()) : nlohmann::json::object();
        const std::string jobId = stringField(acceptedData, "job_id");
        if (jobId.size() != 32 || !std::all_of(jobId.begin(), jobId.end(), [](unsigned char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            })) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "The provider job submission did not return a valid job ID.";
            response.data = accepted;
            response.statusCode = 502;
            return response;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(15);
        auto pollDelay = std::chrono::milliseconds(250);
        while (std::chrono::steady_clock::now() < deadline) {
            auto poll = cli->Get("/providers/compute/jobs/" + jobId);
            if (!poll) {
                Models::CloudResponse response;
                response.success = false;
                response.message = "Provider job polling failed; the operation was not resubmitted. Re-run with the same idempotency key or inspect job " + jobId + ".";
                response.data = {{"job_id", jobId}};
                response.statusCode = 503;
                return response;
            }
            if (poll->status != 200) {
                Models::CloudResponse response = processHttpResponse(poll, "Provider job status retrieved.");
                if (!response.data.is_object()) response.data = nlohmann::json::object();
                response.data["job_id"] = jobId;
                return response;
            }

            nlohmann::json payload;
            try {
                payload = nlohmann::json::parse(poll->body);
            } catch (const nlohmann::json::exception&) {
                Models::CloudResponse response;
                response.success = false;
                response.message = "Provider job status returned malformed JSON; inspect job " + jobId + ".";
                response.data = {{"job_id", jobId}};
                response.statusCode = 502;
                return response;
            }
            const nlohmann::json job = payload.is_object()
                    ? payload.value("data", nlohmann::json::object()) : nlohmann::json::object();
            const std::string state = stringField(job, "status");
            if (state == "succeeded" || state == "failed" || state == "outcome_unknown" || state == "cancelled") {
                const nlohmann::json result = job.is_object()
                        ? job.value("result", nlohmann::json::object()) : nlohmann::json::object();
                Models::CloudResponse response;
                const auto success = result.is_object() ? result.find("success") : result.end();
                response.success = success != result.end() && success->is_boolean() && success->get<bool>() && state == "succeeded";
                response.message = response.success ? successMessage : stringField(result, "message", "Provider job did not succeed.");
                response.data = result.is_object() ? result.value("data", nlohmann::json::object()) : nlohmann::json::object();
                const auto status = result.is_object() ? result.find("http_status") : result.end();
                response.statusCode = response.success ? 200
                        : status != result.end() && status->is_number_integer() ? status->get<int>() : 500;
                if (!response.success && response.data.is_object()) {
                    response.data["job_id"] = jobId;
                    response.data["job_status"] = state;
                }
                return response;
            }
            if (state != "queued" && state != "running") {
                Models::CloudResponse response;
                response.success = false;
                response.message = "Provider job returned an unsupported state; inspect job " + jobId + ".";
                response.data = job;
                response.statusCode = 502;
                return response;
            }
            std::this_thread::sleep_for(pollDelay);
            pollDelay = std::min(pollDelay * 2, std::chrono::milliseconds(2000));
        }

        Models::CloudResponse response;
        response.success = false;
        response.message = "Provider job is still running after the client wait limit; it was not resubmitted. Inspect job " + jobId + " or retry with the same idempotency key.";
        response.data = {{"job_id", jobId}, {"status", "running"}};
        response.statusCode = 504;
        return response;
    }

// --- OpenShift / OpenStack / Proxmox Continuum Operations ---
    Models::CloudResponse CloudAPIClient::getServerHealth() {
        auto res = cli->Get("/health");
        return processHttpResponse(res, "Server health retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getServerVersion() {
        auto res = cli->Get("/server/version");
        return processHttpResponse(res, "Server version metadata retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getGailApiIssues() {
        auto res = cli->Get("/gail/status/api-issues");
        auto apiResponse = processHttpResponse(res, "Gail API issues retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTrainerStatus(int limit) {
        std::string path = "/gail/status/training";
        appendQueryInt(path, "limit", limit);
        auto res = cli->Get(path);
        auto apiResponse = processHttpResponse(res, "Gail trainer status retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingOverview(int historyLimit, int logLimit) {
        std::string path = "/gail/trading/overview";
        appendQueryInt(path, "history_limit", historyLimit);
        appendQueryInt(path, "log_limit", logLimit);
        auto res = cli->Get(path);
        auto apiResponse = processHttpResponse(res, "Trading overview retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingStatus() {
        auto res = cli->Get("/gail/trading/status");
        auto apiResponse = processHttpResponse(res, "Trading bridge status retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingPortfolio() {
        auto res = cli->Get("/gail/trading/portfolio");
        auto apiResponse = processHttpResponse(res, "Portfolio retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingPositions() {
        auto res = cli->Get("/gail/trading/positions");
        auto apiResponse = processHttpResponse(res, "Open positions retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingHistory(int limit) {
        std::string path = "/gail/trading/history";
        appendQueryInt(path, "limit", limit);
        auto res = cli->Get(path);
        auto apiResponse = processHttpResponse(res, "Trade history retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingLogs(int limit) {
        std::string path = "/gail/trading/logs";
        appendQueryInt(path, "limit", limit);
        auto res = cli->Get(path);
        auto apiResponse = processHttpResponse(res, "Activity log retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingExchanges() {
        auto res = cli->Get("/gail/trading/exchanges");
        auto apiResponse = processHttpResponse(res, "Exchanges retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingCurrencies() {
        auto res = cli->Get("/gail/trading/currencies");
        auto apiResponse = processHttpResponse(res, "Currencies retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getGailTradingConfig() {
        auto res = cli->Get("/gail/trading/config");
        auto apiResponse = processHttpResponse(res, "Trading config retrieved.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::setGailTradingConfig(const nlohmann::json& config) {
        auto res = cli->Post("/gail/trading/config", config.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "Trading config updated.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::pauseGailTrading(const nlohmann::json& body) {
        auto res = cli->Post("/gail/trading/pause", body.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "Trading bridge paused.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::resumeGailTrading(const nlohmann::json& body) {
        auto res = cli->Post("/gail/trading/resume", body.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "Trading bridge resumed.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::overrideGailTrading(const nlohmann::json& body) {
        auto res = cli->Post("/gail/trading/override", body.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "Trade override submitted.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::evaluateGailTrading(const nlohmann::json& body) {
        auto res = cli->Post("/gail/trading/evaluate", body.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "Evaluation triggered.");
        unwrapStandardEnvelopeResponse(apiResponse);
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::listOpenShiftResources() {
        auto res = cli->Get("/openshift/resources");
        auto apiResponse = processHttpResponse(res, "OpenShift resources retrieved.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::listOpenShiftClusters() {
        auto res = cli->Get("/openshift/clusters");
        auto apiResponse = processHttpResponse(res, "OpenShift clusters listed.");
        if (apiResponse.success) {
            apiResponse.data = extractClusterArray(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getOpenShiftClusterDetails(const std::string& idOrName) {
        auto res = cli->Get("/openshift/details/" + idOrName);
        auto apiResponse = processHttpResponse(res, "OpenShift cluster details retrieved.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        if (apiResponse.success || (res && res->status != 404)) {
            return apiResponse;
        }

        // Backward compatibility for older servers that do not expose /openshift/details.
        return resolveClusterDetailsFromList("OpenShift", idOrName, listOpenShiftClusters());
    }

    Models::CloudResponse CloudAPIClient::requestOpenShiftCluster(const std::string& name,
                                                                  const std::string& organization,
                                                                  int gpuCount,
                                                                  const std::string& architecture,
                                                                  const std::string& region,
                                                                  const std::string& provider,
                                                                  const std::vector<std::string>& burstTargets) {
        nlohmann::json request_body;
        request_body["name"] = name;
        request_body["organization"] = organization;
        request_body["gpu_count"] = gpuCount;
        request_body["architecture"] = architecture;
        request_body["region"] = region;
        request_body["provider"] = provider;
        if (!burstTargets.empty()) {
            request_body["burst_targets"] = burstTargets;
        }

        auto res = cli->Post("/openshift/clusters/request", request_body.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "OpenShift cluster request submitted.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::listOpenStackResources() {
        auto res = cli->Get("/openstack/resources");
        auto apiResponse = processHttpResponse(res, "OpenStack resources retrieved.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::listOpenStackClusters() {
        auto res = cli->Get("/openstack/clusters");
        auto apiResponse = processHttpResponse(res, "OpenStack clusters listed.");
        if (apiResponse.success) {
            apiResponse.data = extractClusterArray(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getOpenStackClusterDetails(const std::string& idOrName) {
        auto res = cli->Get("/openstack/details/" + idOrName);
        auto apiResponse = processHttpResponse(res, "OpenStack cluster details retrieved.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        if (apiResponse.success || (res && res->status != 404)) {
            return apiResponse;
        }

        // Backward compatibility for older servers that do not expose /openstack/details.
        return resolveClusterDetailsFromList("OpenStack", idOrName, listOpenStackClusters());
    }

    Models::CloudResponse CloudAPIClient::requestOpenStackCluster(const std::string& name,
                                                                  const std::string& organization,
                                                                  int gpuCount,
                                                                  const std::string& architecture,
                                                                  const std::string& region,
                                                                  const std::string& provider,
                                                                  const std::vector<std::string>& burstTargets) {
        nlohmann::json request_body;
        request_body["name"] = name;
        request_body["organization"] = organization;
        request_body["gpu_count"] = gpuCount;
        request_body["architecture"] = architecture;
        request_body["region"] = region;
        request_body["provider"] = provider;
        if (!burstTargets.empty()) {
            request_body["burst_targets"] = burstTargets;
        }

        auto res = cli->Post("/openstack/clusters/request", request_body.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "OpenStack cluster request submitted.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::listProxmoxResources() {
        auto res = cli->Get("/proxmox/resources");
        auto apiResponse = processHttpResponse(res, "Proxmox resources retrieved.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::listProxmoxClusters() {
        auto res = cli->Get("/proxmox/clusters");
        auto apiResponse = processHttpResponse(res, "Proxmox clusters listed.");
        if (apiResponse.success) {
            apiResponse.data = extractClusterArray(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::getProxmoxClusterDetails(const std::string& idOrName) {
        auto res = cli->Get("/proxmox/details/" + idOrName);
        auto apiResponse = processHttpResponse(res, "Proxmox cluster details retrieved.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        if (apiResponse.success || (res && res->status != 404)) {
            return apiResponse;
        }

        // Backward compatibility for older servers that do not expose /proxmox/details.
        return resolveClusterDetailsFromList("Proxmox", idOrName, listProxmoxClusters());
    }

    Models::CloudResponse CloudAPIClient::requestProxmoxCluster(const std::string& name,
                                                                const std::string& organization,
                                                                int gpuCount,
                                                                const std::string& architecture,
                                                                const std::string& region,
                                                                const std::string& provider,
                                                                const std::vector<std::string>& burstTargets) {
        nlohmann::json request_body;
        request_body["name"] = name;
        request_body["organization"] = organization;
        request_body["gpu_count"] = gpuCount;
        request_body["architecture"] = architecture;
        request_body["region"] = region;
        request_body["provider"] = provider;
        if (!burstTargets.empty()) {
            request_body["burst_targets"] = burstTargets;
        }

        auto res = cli->Post("/proxmox/clusters/request", request_body.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "Proxmox cluster request submitted.");
        if (apiResponse.success) {
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::recruitNode(const nlohmann::json& requestPayload) {
        auto res = cli->Post("/node/recruit", requestPayload.dump(), "application/json");
        return processHttpResponse(res, "Node recruitment request submitted.");
    }

// --- Tracey Operations ---
    Models::CloudResponse CloudAPIClient::traceyHeartbeat(const nlohmann::json& heartbeatPayload) {
        auto res = cli->Post("/tracey/agents/heartbeat", heartbeatPayload.dump(), "application/json");
        return processHttpResponse(res, "Tracey heartbeat submitted.");
    }

    Models::CloudResponse CloudAPIClient::listTraceyAgents() {
        auto res = cli->Get("/tracey/agents");
        return processHttpResponse(res, "Tracey agents listed.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAnalytics(int windowSeconds, int bucketSeconds, int logLimit) {
        std::string path = "/tracey/analytics";
        appendQueryInt(path, "window_seconds", windowSeconds);
        appendQueryInt(path, "bucket_seconds", bucketSeconds);
        appendQueryInt(path, "log_limit", logLimit);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Tracey analytics retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyFleet(const TraceySimulationQuery& simulation) {
        std::string path = "/tracey/fleet";
        appendTraceySimulationQuery(path, simulation);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Tracey fleet view retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAdaptive(const std::string& policy) {
        std::string path = "/tracey/adaptive";
        appendQueryString(path, "policy", policy);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Tracey adaptive loop retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyCveStatus() {
        auto res = cli->Get("/tracey/cve/status");
        return processHttpResponse(res, "Tracey CVE mirror status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAssessmentFleet() {
        auto res = cli->Get("/tracey/assessment/fleet");
        return processHttpResponse(res, "Tracey fleet compromise assessment retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAssessmentPlan(const std::string& agentId) {
        auto res = cli->Get("/tracey/agents/" + agentId + "/assessment/plan");
        return processHttpResponse(res, "Tracey assessment plan retrieved.");
    }

    Models::CloudResponse CloudAPIClient::submitTraceyAssessmentReport(const std::string& agentId,
                                                                       const nlohmann::json& reportPayload) {
        auto res = cli->Post(
                "/tracey/agents/" + agentId + "/assessment/report",
                reportPayload.dump(),
                "application/json"
        );
        return processHttpResponse(res, "Tracey assessment report submitted.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAiLabStatus() {
        auto res = cli->Get("/tracey/ai-lab");
        return processHttpResponse(res, "Tracey AI lab reports retrieved.");
    }

    Models::CloudResponse CloudAPIClient::submitTraceyAiLabReport(const nlohmann::json& reportPayload) {
        auto res = cli->Post(
                "/tracey/ai-lab/report",
                reportPayload.dump(),
                "application/json"
        );
        return processHttpResponse(res, "Tracey AI lab report submitted.");
    }

    Models::CloudResponse CloudAPIClient::listTraceyRacks() {
        auto res = cli->Get("/tracey/racks");
        return processHttpResponse(res, "Tracey racks listed.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyRackDetails(const std::string& rackId,
                                                               const TraceySimulationQuery& simulation) {
        std::string path = "/tracey/racks/" + rackId;
        appendTraceySimulationQuery(path, simulation);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Tracey rack details retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAgentAnalysis(const std::string& agentId,
                                                                 int windowSeconds,
                                                                 int bucketSeconds,
                                                                 int logLimit) {
        std::string path = "/tracey/agents/" + agentId + "/analysis";
        appendQueryInt(path, "window_seconds", windowSeconds);
        appendQueryInt(path, "bucket_seconds", bucketSeconds);
        appendQueryInt(path, "log_limit", logLimit);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Tracey agent analysis retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAgentServer(const std::string& agentId,
                                                               const TraceySimulationQuery& simulation) {
        std::string path = "/tracey/agents/" + agentId + "/server";
        appendTraceySimulationQuery(path, simulation);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Tracey server telemetry retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAgentGpu(const std::string& agentId,
                                                            const std::string& gpuId,
                                                            const TraceySimulationQuery& simulation) {
        std::string path = "/tracey/agents/" + agentId + "/gpus/" + gpuId + "/telemetry";
        appendTraceySimulationQuery(path, simulation);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Tracey GPU telemetry retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAgentCompromise(const std::string& agentId) {
        auto res = cli->Get("/tracey/agents/" + agentId + "/compromise");
        return processHttpResponse(res, "Tracey compromise assessment retrieved.");
    }

    Models::CloudResponse CloudAPIClient::controlTraceyAgent(const std::string& agentId, const nlohmann::json& controlPayload) {
        auto res = cli->Post("/tracey/agents/" + agentId + "/control", controlPayload.dump(), "application/json");
        return processHttpResponse(res, "Tracey control request submitted.");
    }

    Models::CloudResponse CloudAPIClient::getTraceyAgentDeepDive(const std::string& agentId) {
        auto res = cli->Get("/tracey/agents/" + agentId + "/deepdive");
        return processHttpResponse(res, "Tracey deep-dive retrieved.");
    }

// --- AARNN Operations ---
    Models::CloudResponse CloudAPIClient::aarnnEndpoints() {
        auto res = cli->Get("/aarnn/endpoints");
        auto apiResponse = processHttpResponse(res, "AARNN endpoints retrieved.");
        if (apiResponse.data.is_object()) {
            if (apiResponse.data.contains("message") && apiResponse.data["message"].is_string()) {
                apiResponse.message = apiResponse.data["message"].get<std::string>();
            }
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::aarnnInventory(const std::string& clusterId,
                                                         const std::string& orchestratorId) {
        std::string path = "/aarnn/inventory";
        appendQueryString(path, "cluster_id", clusterId);
        appendQueryString(path, "orchestrator_id", orchestratorId);
        auto res = cli->Get(path);
        auto apiResponse = processHttpResponse(res, "AARNN inventory retrieved.");
        if (apiResponse.data.is_object()) {
            if (apiResponse.data.contains("message") && apiResponse.data["message"].is_string()) {
                apiResponse.message = apiResponse.data["message"].get<std::string>();
            }
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::aarnnProxy(const std::string& plane,
                                                     const std::string& method,
                                                     const std::string& path,
                                                     const nlohmann::json& jsonPayload,
                                                     const std::string& rawBody,
                                                     const std::string& contentType,
                                                     const std::string& clusterId,
                                                     const std::string& orchestratorId) {
        nlohmann::json requestBody = {
                {"method", method},
                {"path", path}
        };
        if (!jsonPayload.is_null()) {
            requestBody["json"] = jsonPayload;
        }
        if (!rawBody.empty()) {
            requestBody["body"] = rawBody;
        }
        if (!contentType.empty()) {
            requestBody["content_type"] = contentType;
        }
        if (!clusterId.empty()) {
            requestBody["cluster_id"] = clusterId;
        }
        if (!orchestratorId.empty()) {
            requestBody["orchestrator_id"] = orchestratorId;
        }

        std::string proxyPath = "/aarnn/proxy/" + plane;
        auto res = cli->Post(proxyPath, requestBody.dump(), "application/json");
        auto apiResponse = processHttpResponse(res, "AARNN proxy request completed.");
        if (apiResponse.data.is_object()) {
            if (apiResponse.data.contains("message") && apiResponse.data["message"].is_string()) {
                apiResponse.message = apiResponse.data["message"].get<std::string>();
            }
            apiResponse.data = unwrapEnvelopeData(apiResponse.data);
        }
        return apiResponse;
    }

    Models::CloudResponse CloudAPIClient::aarnnRuntimeResources() {
        auto res = cli->Get("/aarnn/runtime/resources");
        return processHttpResponse(res, "AARNN runtime resources retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getGithubActionsWorkflow(const std::string& workflowId) {
        std::string path = "/github/actions/workflow";
        if (!workflowId.empty()) path += "?workflow_id=" + encodeQueryValue(workflowId);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Configured GitHub Actions workflow retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getDeployPlaybooks() {
        auto res = cli->Get("/deploy/playbooks");
        return processHttpResponse(res, "Deploy playbooks retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getDeployRuns(const std::string& limit) {
        std::string path = "/deploy/runs";
        if (!limit.empty()) path += "?limit=" + encodeQueryValue(limit);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Deploy runs retrieved.");
    }

    Models::CloudResponse CloudAPIClient::queueDeployRun(const std::string& playbook, bool apply) {
        const nlohmann::json request = {{"playbook", playbook}, {"apply", apply}};
        auto res = cli->Post("/deploy/runs", request.dump(), "application/json");
        return processHttpResponse(res, apply ? "Deploy queued." : "Rehearsal queued.");
    }

    Models::CloudResponse CloudAPIClient::getDeployRun(const std::string& runId) {
        auto res = cli->Get("/deploy/runs/" + encodeQueryValue(runId));
        return processHttpResponse(res, "Deploy run retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getDeployRunLog(const std::string& runId) {
        auto res = cli->Get("/deploy/runs/" + encodeQueryValue(runId) + "/log");
        return processHttpResponse(res, "Deploy log retrieved.");
    }

    Models::CloudResponse CloudAPIClient::dispatchGithubActionsTask(const nlohmann::json& request) {
        if (!request.is_object()) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "GitHub Actions task request must be a JSON object.";
            response.data = nlohmann::json::object();
            response.statusCode = 400;
            return response;
        }
        auto res = cli->Post("/github/actions/dispatch", request.dump(), "application/json");
        return processHttpResponse(res, "Trusted GitHub Actions task submitted.");
    }

    Models::CloudResponse CloudAPIClient::getGithubActionsTask(const std::string& taskId) {
        if (!isValidGithubTaskId(taskId)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "A canonical GitHub Actions task UUID is required.";
            response.data = nlohmann::json::object();
            response.statusCode = 400;
            return response;
        }
        auto res = cli->Get("/github/actions/tasks/" + taskId);
        return processHttpResponse(res, "GitHub Actions task status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::getGithubActionsRun(const std::string& runId,
                                                               const std::string& taskId) {
        if (!isValidGithubRunId(runId) || !isValidGithubTaskId(taskId)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "A numeric run ID and canonical task UUID are required.";
            response.data = nlohmann::json::object();
            response.statusCode = 400;
            return response;
        }
        std::string path = "/github/actions/runs/" + runId + "?task_id=" + encodeQueryValue(taskId);
        auto res = cli->Get(path);
        return processHttpResponse(res, "Registered GitHub Actions run status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::cancelGithubActionsRun(const std::string& runId,
                                                                  const std::string& taskId) {
        if (!isValidGithubRunId(runId) || !isValidGithubTaskId(taskId)) {
            Models::CloudResponse response;
            response.success = false;
            response.message = "A numeric run ID and canonical task UUID are required.";
            response.data = nlohmann::json::object();
            response.statusCode = 400;
            return response;
        }
        std::string path = "/github/actions/runs/" + runId + "/cancel?task_id=" + encodeQueryValue(taskId);
        auto res = cli->Post(path, "{}", "application/json");
        return processHttpResponse(res, "Cancellation requested for the registered GitHub Actions run.");
    }

    Models::CloudResponse CloudAPIClient::downloadGithubActionsRunResult(const std::string& runId,
                                                                         const std::string& taskId,
                                                                         const std::string& outputPath) {
        constexpr std::size_t maxResultBytes = 64U * 1024U * 1024U;
        Models::CloudResponse response;
        response.success = false;
        response.data = nlohmann::json::object();
        response.statusCode = 400;
        if (!isValidGithubRunId(runId) || !isValidGithubTaskId(taskId) || outputPath.empty()) {
            response.message = "A numeric run ID, canonical task UUID and output path are required.";
            return response;
        }

        const std::filesystem::path target(outputPath);
        std::error_code filesystemError;
        if (pathEntryExists(target, filesystemError) || filesystemError) {
            response.statusCode = filesystemError ? 400 : 409;
            response.message = filesystemError ? "The result output path could not be inspected."
                                               : "Refusing to overwrite an existing result file.";
            return response;
        }

        std::string path = "/github/actions/runs/" + runId + "/result?task_id=" + encodeQueryValue(taskId);
        auto res = cli->Get(path);
        if (!res || res->status < 200 || res->status >= 300) {
            return processHttpResponse(res, "GitHub Actions result download failed.");
        }
        if (res->body.size() > maxResultBytes) {
            response.statusCode = 413;
            response.message = "GitHub Actions result exceeds the 64 MiB transfer limit.";
            return response;
        }
        const std::string contentType = res->get_header_value("Content-Type");
        if (contentType.rfind("application/zip", 0) != 0) {
            response.statusCode = 502;
            response.message = "Continuum returned an unexpected result content type.";
            return response;
        }

        std::filesystem::path temporary = target;
        temporary += ".partial-" + runId + "-" + taskId;
        filesystemError.clear();
        if (pathEntryExists(temporary, filesystemError) || filesystemError) {
            response.statusCode = 409;
            response.message = "A partial result file already exists at the selected output path.";
            return response;
        }
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::out | std::ios::trunc);
            if (!output.is_open()) {
                response.statusCode = 400;
                response.message = "The selected result output path could not be opened.";
                return response;
            }
            output.write(res->body.data(), static_cast<std::streamsize>(res->body.size()));
            output.close();
            if (!output) {
                std::filesystem::remove(temporary, filesystemError);
                response.statusCode = 500;
                response.message = "The bounded result archive could not be written.";
                return response;
            }
        }

        filesystemError.clear();
        if (pathEntryExists(target, filesystemError) || filesystemError) {
            std::filesystem::remove(temporary, filesystemError);
            response.statusCode = 409;
            response.message = "Refusing to overwrite an existing result file.";
            return response;
        }
        std::filesystem::rename(temporary, target, filesystemError);
        if (filesystemError) {
            std::filesystem::remove(temporary, filesystemError);
            response.statusCode = 500;
            response.message = "The result archive could not be moved into place.";
            return response;
        }

        response.success = true;
        response.statusCode = 200;
        response.message = "Bounded GitHub Actions result archive downloaded through Continuum.";
        response.data = {{"run_id", runId}, {"task_id", taskId}, {"path", target.string()},
                         {"bytes", res->body.size()}};
        return response;
    }

// --- Server-side Connection Management ---
    Models::CloudResponse CloudAPIClient::getServerConnectionStatus() {
        auto res = cli->Get("/connections/status");
        return processHttpResponse(res, "Server connection status retrieved.");
    }

    Models::CloudResponse CloudAPIClient::makeServerConnection(const std::string& name,
                                                               const std::string& endpoint,
                                                               bool setDefault) {
        nlohmann::json requestBody = {
                {"name", name},
                {"endpoint", endpoint},
                {"setDefault", setDefault}
        };
        auto res = cli->Post("/connections/make", requestBody.dump(), "application/json");
        return processHttpResponse(res, "Server connection created.");
    }

    Models::CloudResponse CloudAPIClient::dropServerConnection(const std::string& name) {
        auto res = cli->Delete("/connections/" + name);
        return processHttpResponse(res, "Server connection removed.");
    }

    Models::CloudResponse CloudAPIClient::listServerConnections() {
        auto res = cli->Get("/connections");
        return processHttpResponse(res, "Server connections listed.");
    }

    Models::CloudResponse CloudAPIClient::selectServerConnection(const std::string& name) {
        nlohmann::json requestBody = {{"name", name}};
        auto res = cli->Post("/connections/select", requestBody.dump(), "application/json");
        return processHttpResponse(res, "Server connection selected.");
    }

// --- Connection Management ---
    Models::CloudResponse CloudAPIClient::getConnectionStatus() {
        if (currentConnectionName.empty()) {
            return {false,
                    "No default connection set. Please use 'nmc connection make --default' or 'nmc connection select' to set one.",
                    nlohmann::json{{"isActive", false}, {"status", "unset"}}};
        }

        auto it = std::find_if(connections.begin(), connections.end(),
                               [this](const Models::Connection& conn) { return conn.name == currentConnectionName; });

        if (it == connections.end()) {
            // This indicates an inconsistency where currentConnectionName is set but the connection itself is not in the list.
            currentConnectionName = ""; // Clear inconsistent state
            saveConnections(true); // Save to reflect the cleared state
            return {false,
                    "Current connection details not found, though a name was set. This indicates an inconsistency. Resetting default. Please select a connection.",
                    nlohmann::json{{"isActive", false}, {"status", "inconsistent"}}};
        }

        // Probe the selected endpoint with a tolerant fallback chain so older
        // server versions still report useful reachability information.
        std::unique_ptr<httplib::Client> tempCli;
        initCliFromUrl(tempCli, it->endpoint, host, port);
        tempCli->set_connection_timeout(5);
        tempCli->set_read_timeout(10);
        tempCli->set_write_timeout(10);
        applyAuthHeaders(*tempCli, resolveAuthToken());

        std::string probePath = "/health";
        int probeHttpStatus = 0;
        std::string status = "unhealthy";
        std::string diagnostic = "";
        bool reachable = false;
        bool healthy = false;

        // Probe in priority order and keep going when a route is unavailable or
        // returns a non-fatal status, so older server versions are detected as
        // reachable instead of being marked unhealthy immediately.
        const std::array<std::string, 3> probeChain = {
                "/health",
                "/server/version",
                "/connections/status"
        };

        for (const auto& path : probeChain) {
            const httplib::Result probe = tempCli->Get(path);
            probePath = path;

            if (!probe) {
                probeHttpStatus = 0;
                diagnostic = "Probe to " + path + " failed: " + httplib::to_string(probe.error());
                continue;
            }

            probeHttpStatus = probe->status;
            reachable = true;

            if (probe->status >= 200 && probe->status < 300) {
                healthy = true;
                status = "healthy";
                diagnostic.clear();
                break;
            }

            if (probe->status == 401 || probe->status == 403) {
                status = "reachable_auth_required";
                diagnostic = "Endpoint is reachable but authentication failed.";
                break;
            }

            // Route-missing statuses are not treated as hard failure because
            // older server builds may not expose every probe endpoint.
            if (probe->status == 404 || probe->status == 405) {
                status = "reachable_unknown_health";
                diagnostic = "Endpoint is reachable but health route is unavailable.";
                continue;
            }

            status = "reachable_unknown_health";
            diagnostic = "HTTP status " + std::to_string(probe->status) + " from " + path + ".";
        }

        Models::CloudResponse response;
        if (reachable) {
            response.success = true;
            if (healthy) {
                response.message = "Current connection: " + it->name + " (" + it->endpoint + ") is active and healthy.";
            } else if (status == "reachable_auth_required") {
                response.message = "Current connection: " + it->name + " (" + it->endpoint + ") is reachable, but authentication is required.";
            } else {
                response.message = "Current connection: " + it->name + " (" + it->endpoint + ") is reachable.";
            }
            response.data = nlohmann::json{
                    {"name", it->name},
                    {"endpoint", it->endpoint},
                    {"isActive", it->isActive},
                    {"status", status},
                    {"probe_path", probePath},
                    {"probe_http_status", probeHttpStatus},
                    {"diagnostic", diagnostic}
            };
        } else {
            response.success = false;
            response.message = "Connection to " + it->name + " (" + it->endpoint + ") failed. " + diagnostic;
            response.data = nlohmann::json{
                    {"name", it->name},
                    {"endpoint", it->endpoint},
                    {"isActive", it->isActive},
                    {"status", "unhealthy"},
                    {"probe_path", probePath},
                    {"probe_http_status", probeHttpStatus},
                    {"diagnostic", diagnostic}
            };
        }
        return response;
    }

    Models::CloudResponse CloudAPIClient::makeConnection(const std::string& name, const std::string& endpoint, bool setDefault) {
        return makeConnection(name, endpoint, setDefault, "");
    }

    Models::CloudResponse CloudAPIClient::makeConnection(const std::string& name, const std::string& endpoint, bool setDefault, const std::string& token) {
        auto it = std::find_if(connections.begin(), connections.end(),
                               [&name](const Models::Connection& conn) { return conn.name == name; });

        if (it != connections.end()) {
            return {false, "Connection with name '" + name + "' already exists. Use 'drop' first or choose a different name.", nlohmann::json()};
        }

        connections.emplace_back(name, endpoint, setDefault, token); // New connection
        if (setDefault) {
            // Deactivate old default connection and set new one
            for (auto& conn : connections) {
                if (conn.name != name) {
                    conn.isActive = false;
                }
            }
            currentConnectionName = name;
        }
        saveConnections(true); // Save changes after making a connection
        auto& newConn = connections.back();
        initCliFromUrl(cli, newConn.endpoint, host, port);
        applyAuthHeaders();
        return {true,
                "Connection '" + name + "' created" + (setDefault ? " and set as default." : "."),
                nlohmann::json{{"name", name}, {"endpoint", endpoint}, {"default_set", setDefault}}};
    }

    Models::CloudResponse CloudAPIClient::dropConnection(const std::string& name) {
        auto initial_size = connections.size();
        connections.erase(std::remove_if(connections.begin(), connections.end(),
                                         [&name](const Models::Connection& conn) { return conn.name == name; }),
                          connections.end());

        if (connections.size() < initial_size) {
            if (currentConnectionName == name) {
                currentConnectionName = ""; // Dropped the current active connection
                saveConnections(true); // Save to reflect the cleared state
                return {true,
                        "Connection '" + name + "' dropped. No default connection now.",
                        nlohmann::json{{"dropped_name", name}, {"default_unset", true}}};
            }
            saveConnections(true); // Save changes after dropping a connection
            return {true,
                    "Connection '" + name + "' dropped.",
                    nlohmann::json{{"dropped_name", name}, {"default_unset", false}}};
        }
        return {false, "Connection with name '" + name + "' not found.", nlohmann::json()};
    }

    Models::CloudResponse CloudAPIClient::listConnections() {
        /// loadConnections(false); // Load latest connections from file
        nlohmann::json connections_json = nlohmann::json::array();
        for (const auto& conn : connections) {
            connections_json.push_back({
                                               {"name", conn.name},
                                               {"endpoint", conn.endpoint},
                                               {"isActive", conn.isActive},
                                               {"isDefault", conn.isActive && (conn.name == currentConnectionName)}
                                       });
        }
        std::string message;
        if (connections_json.empty()) {
            message = "No connections available.";
        } else {
            message = "Connections: " + std::to_string(connections_json.size());
        }
        return {true, message, connections_json};
    }

    Models::CloudResponse CloudAPIClient::selectConnection(const std::string& name) {
        auto it = std::find_if(connections.begin(), connections.end(),
                               [&name](const Models::Connection& conn) { return conn.name == name; });

        if (it == connections.end()) {
            return {false, "Connection with name '" + name + "' not found.", nlohmann::json()};
        }

        // Deactivate old active connection
        for (auto& conn : connections) {
            conn.isActive = false;
        }
        // Set new active connection
        it->isActive = true;
        currentConnectionName = name;
        saveConnections(true); // Save changes after selecting a connection
        initCliFromUrl(cli, it->endpoint, host, port);
        applyAuthHeaders();

        return {true,
                "Connection '" + name + "' selected as default.",
                nlohmann::json{{"selected_name", name}, {"endpoint", it->endpoint}}};
    }

    Models::CloudResponse CloudAPIClient::unsetDefaultConnection() {
        if (currentConnectionName.empty()) {
            return {true, "No default connection is currently set.", nlohmann::json()};
        }

        // Find the current active connection and deactivate it
        auto it = std::find_if(connections.begin(), connections.end(),
                               [this](const Models::Connection& conn) { return conn.name == currentConnectionName; });
        if (it != connections.end()) {
            it->isActive = false;
        }
        std::string unset_name = currentConnectionName;
        currentConnectionName = ""; // Clear the default connection name
        saveConnections(true); // Save changes after unsetting default
        // no default: go back to the original host:port
        cli = std::make_unique<httplib::Client>(host, port);
        cli->set_connection_timeout(5);
        cli->set_read_timeout(180);
        cli->set_write_timeout(180);
        applyAuthHeaders();
        return {true,
                "Default connection '" + unset_name + "' unset successfully.",
                nlohmann::json{{"unset_name", unset_name}}};
    }

    Models::CloudResponse CloudAPIClient::setConnectionToken(const std::string& name, const std::string& token) {
        auto it = std::find_if(connections.begin(), connections.end(),
                               [&name](const Models::Connection& conn) { return conn.name == name; });
        if (it == connections.end()) {
            return {false, "Connection with name '" + name + "' not found.", nlohmann::json()};
        }
        it->token = token;
        saveConnections(true);
        if (currentConnectionName == name) {
            applyAuthHeaders();
        }
        return {true, "Token updated for connection '" + name + "'.", nlohmann::json{{"name", name}}};
    }

    Models::CloudResponse CloudAPIClient::clearConnectionToken(const std::string& name) {
        auto it = std::find_if(connections.begin(), connections.end(),
                               [&name](const Models::Connection& conn) { return conn.name == name; });
        if (it == connections.end()) {
            return {false, "Connection with name '" + name + "' not found.", nlohmann::json()};
        }
        it->token.clear();
        saveConnections(true);
        if (currentConnectionName == name) {
            applyAuthHeaders();
        }
        return {true, "Token cleared for connection '" + name + "'.", nlohmann::json{{"name", name}}};
    }

    bool CloudAPIClient::hasDefaultConnection() const {
        return !currentConnectionName.empty();
    }

    std::optional<Models::Connection> CloudAPIClient::getDefaultConnection() const {
        if (currentConnectionName.empty()) {
            return std::nullopt;
        }
        auto it = std::find_if(connections.begin(), connections.end(),
                               [this](const Models::Connection& conn) { return conn.name == currentConnectionName; });
        if (it != connections.end()) {
            return *it;
        }
        return std::nullopt; // Should not happen if currentConnectionName is consistent
    }

    // --- Persistence Methods ---
    // Saved schema:
    // {
    //   "connections": [{"name": "...", "endpoint": "...", "isActive": bool, "token": "..."}],
    //   "default_connection": "name-or-empty"
    // }
    void CloudAPIClient::loadConnections(bool showMessage) {
        std::ifstream configFile(configFilePath);
        if (!configFile.is_open()) {
            if (showMessage == true) {
                std::cout << "Info: Configuration file not found. Creating a new one at " << configFilePath
                          << std::endl;
            }

            // Ensure the directory exists (e.g., ~/.nmc/)
            try {
                std::filesystem::path path(configFilePath);
                if (path.has_parent_path()) {
                    std::filesystem::create_directories(path.parent_path());
                }
            } catch (const std::filesystem::filesystem_error &e) {
                std::cerr << "Error: Could not create directory for config file: " << e.what() << std::endl;
                // Even if directory creation fails, proceed to create an in-memory config
            }

            // Create a default, empty configuration structure
            connectionsConfig["connections"] = nlohmann::json::array();
            connectionsConfig["default_connection"] = "";
            connections.clear();
            currentConnectionName.clear();

            // Save the new empty config file, but don't show a "saved" message
            saveConnections(false);
            return;
        }

        try {
            configFile >> connectionsConfig;
            std::cerr << "Info: Connections loaded from " << configFilePath << std::endl;
        } catch (const nlohmann::json::parse_error &e) {
            std::cerr << "Error: Could not parse config file " << configFilePath << ". It might be corrupted. "
                      << e.what() << std::endl;
            // Initialises with an empty config to prevent crashes
            connectionsConfig["connections"] = nlohmann::json::array();
            connectionsConfig["default_connection"] = "";
        }
        try {
            auto perms = std::filesystem::status(configFilePath).permissions();
            if ((perms & std::filesystem::perms::group_read) != std::filesystem::perms::none
                || (perms & std::filesystem::perms::others_read) != std::filesystem::perms::none) {
                std::cerr << "Warning: Config file permissions are too open. Recommended: owner read/write only."
                          << std::endl;
            }
        } catch (const std::exception&) {
            // Non-fatal: permission checks are best-effort.
        }
        // Mirror serialized state into in-memory objects.
        connections.clear();
        for (auto &j: connectionsConfig["connections"]) {
            Models::Connection c;
            c.name = j["name"].get<std::string>();
            c.endpoint = j["endpoint"].get<std::string>();
            c.isActive = j.value("isActive", false);
            c.token = j.value("token", "");
            connections.push_back(std::move(c));
        }
        currentConnectionName = connectionsConfig.value("default_connection", "");
    }

    void CloudAPIClient::saveConnections(bool showMessage) {
        // Mirror in-memory connection state back to serialized config.
        nlohmann::json arr = nlohmann::json::array();
            for (auto& conn : connections) {
                arr.push_back({
                    {"name",     conn.name},
                    {"endpoint", conn.endpoint},
                    {"isActive", conn.isActive},
                    {"token", conn.token}
                 });
            }
        connectionsConfig["connections"]           = std::move(arr);
        connectionsConfig["default_connection"] = currentConnectionName;

        std::ofstream configFile(configFilePath);
        if (!configFile.is_open()) {
            std::cerr << "Error: Could not open config file for writing at " << configFilePath << std::endl;
            return;
        }
        configFile << connectionsConfig.dump(4); // Pretty-print JSON with 4-space indent
        if (showMessage) {
            std::cout << "Info: Connections saved to " << configFilePath << std::endl;
        }
        configFile.close();
        try {
            std::filesystem::permissions(
                    configFilePath,
                    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                    std::filesystem::perm_options::replace);
        } catch (const std::exception&) {
            // Non-fatal: continue if filesystem permissions cannot be set.
        }
    }

    std::string CloudAPIClient::resolveAuthToken() const {
        // Keep this precedence in sync with docs/ARCHITECTURE.md.
        std::string token = getenvOrEmpty("NMC_OIDC_ACCESS_TOKEN");
        if (!token.empty()) return token;
        token = getenvOrEmpty("NM_OIDC_ACCESS_TOKEN");
        if (!token.empty()) return token;
        token = getenvOrEmpty("NMC_BEARER_TOKEN");
        if (!token.empty()) return token;
        token = getenvOrEmpty("NM_BEARER_TOKEN");
        if (!token.empty()) return token;

        if (!currentConnectionName.empty()) {
            auto it = std::find_if(connections.begin(), connections.end(),
                                   [this](const Models::Connection& conn) { return conn.name == currentConnectionName; });
            if (it != connections.end() && !it->token.empty()) {
                return it->token;
            }
        }
        for (const auto& conn : connections) {
            if (conn.isActive && !conn.token.empty()) {
                return conn.token;
            }
        }
        token = getenvOrEmpty("NMC_AUTH_TOKEN");
        if (!token.empty()) return token;
        token = getenvOrEmpty("NM_AUTH_TOKEN");
        return token;
    }

    void CloudAPIClient::applyAuthHeaders() {
        if (!cli) return;
        const std::string token = resolveAuthToken();
        applyAuthHeaders(*cli, token);
    }

    void CloudAPIClient::applyAuthHeaders(httplib::Client& client, const std::string& token) const {
        httplib::Headers headers;
        if (!token.empty()) {
            headers.emplace("Authorization", "Bearer " + token);
        }
        client.set_default_headers(headers);
    }


} // namespace NMC::Core
