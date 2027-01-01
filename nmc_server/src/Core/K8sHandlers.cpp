// src/Core/K8sHandlers.cpp
#include "K8sHandlers.h"
#include "KubernetesMergePatch.h"
#include "Utils.h" // For Utils::generateUniqueId
#include <algorithm> // Not as much needed now, but keeping for general utility
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string> // Required for std::to_string
#include <system_error>
#include <utility>
#include <vector>

// Include necessary headers for Kubernetes C client types
#include <kubernetes/include/apiClient.h> // For apiClient_t
#include <kubernetes/include/generic.h>   // For genericClient_t, genericClient_create, genericClient_free
#include <kubernetes/include/keyValuePair.h> // For keyValuePair_t
#include <kubernetes/api/CoreV1API.h>     // For CoreV1API functions

namespace {
    constexpr curl_off_t maxBoundedPodListBytes = 8 * 1024 * 1024;

    /// Strict RFC 4648 base64 decoder (standard alphabet, '=' padding,
    /// whitespace ignored) for Kubernetes Secret data.
    bool decodeBase64(const std::string& input, std::string& output) {
        output.clear();
        uint32_t buffer = 0;
        int bits = 0;
        size_t padding = 0;
        for (const char ch : input) {
            if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') {
                continue;
            }
            if (ch == '=') {
                ++padding;
                continue;
            }
            if (padding > 0) {
                return false; // data after padding
            }
            int value = -1;
            if (ch >= 'A' && ch <= 'Z') value = ch - 'A';
            else if (ch >= 'a' && ch <= 'z') value = ch - 'a' + 26;
            else if (ch >= '0' && ch <= '9') value = ch - '0' + 52;
            else if (ch == '+') value = 62;
            else if (ch == '/') value = 63;
            if (value < 0) {
                return false;
            }
            buffer = (buffer << 6) | static_cast<uint32_t>(value);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                output.push_back(static_cast<char>((buffer >> bits) & 0xFFU));
            }
        }
        return padding <= 2;
    }

    struct ScopedKubernetesDeadline {
        apiClient_t* client;
        decltype(apiClient_t::progress_func) previous;
        void* previousData;
        std::chrono::steady_clock::time_point deadline;
        ScopedKubernetesDeadline(apiClient_t* c, int seconds)
            : client(c), previous(c ? c->progress_func : nullptr),
              previousData(c ? c->progress_data : nullptr),
              deadline(std::chrono::steady_clock::now() + std::chrono::seconds(seconds)) {
            if (client) {
                client->progress_data = this;
                client->progress_func = [](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
                    return std::chrono::steady_clock::now() >= static_cast<ScopedKubernetesDeadline*>(data)->deadline ? 1 : 0;
                };
            }
        }
        ~ScopedKubernetesDeadline() {
            if (client) { client->progress_func = previous; client->progress_data = previousData; }
        }
    };

    struct BoundedWorkloadLogDownload {
        curl_off_t maxBytes;
        bool exceeded{false};
    };

    int abortOversizedPodList(void* limitPointer,
                              curl_off_t downloadTotal,
                              curl_off_t downloadNow,
                              curl_off_t,
                              curl_off_t) {
        const auto* limit = static_cast<const curl_off_t*>(limitPointer);
        return limit && (downloadNow > *limit || downloadTotal > *limit) ? 1 : 0;
    }

    int abortOversizedWorkloadLog(void* limitPointer,
                                  curl_off_t downloadTotal,
                                  curl_off_t downloadNow,
                                  curl_off_t,
                                  curl_off_t) {
        auto* limit = static_cast<BoundedWorkloadLogDownload*>(limitPointer);
        if (!limit || (downloadNow <= limit->maxBytes && downloadTotal <= limit->maxBytes)) {
            return 0;
        }
        limit->exceeded = true;
        return 1;
    }

    // After a 401 the client keeps the body and would put it in front of the
    // next answer. Without an answer it keeps the status of the call before.
    void clearLastAnswer(apiClient_t* client) {
        free(client->dataReceived);
        client->dataReceived = nullptr;
        client->dataReceivedLen = 0;
        client->response_code = 0;
    }

    std::optional<std::string> readBoundedWorkloadLog(apiClient_t* client,
                                                       const std::string& podName,
                                                       const std::string& namespaceName,
                                                       const std::string& containerName,
                                                       int sinceSeconds,
                                                       int tailLines,
                                                       int maxBytes,
                                                       bool previous,
                                                       bool& truncated) {
        if (!client || maxBytes <= 0) return std::nullopt;

        if (client->dataReceived) {
            free(client->dataReceived);
            client->dataReceived = nullptr;
            client->dataReceivedLen = 0;
        }
        client->response_code = 0;

        // The Kubernetes pod-log endpoint returns text/plain, but the live
        // K3s API rejects Accept: text/plain with HTTP 406 because its API
        // negotiation accepts Kubernetes representations such as
        // application/json. Request one supported representation; the log
        // subresource still returns the raw text stream. Keep the
        // authenticated Kubernetes client's TLS and bearer-token settings.
        list_t* acceptedTypes = list_createList();
        if (!acceptedTypes) return std::nullopt;
        list_addElement(acceptedTypes, const_cast<char*>("application/json"));

        const std::string requestPath =
                "/api/v1/namespaces/" + namespaceName + "/pods/" + podName + "/log"
                + "?container=" + containerName
                + "&follow=0"
                + "&limitBytes=" + std::to_string(maxBytes)
                + "&previous=" + (previous ? "1" : "0")
                + "&sinceSeconds=" + std::to_string(sinceSeconds)
                + "&tailLines=" + std::to_string(tailLines)
                + "&timestamps=1";

        BoundedWorkloadLogDownload downloadLimit{static_cast<curl_off_t>(maxBytes)};
        auto* previousProgressFunction = client->progress_func;
        void* previousProgressData = client->progress_data;
        client->progress_func = abortOversizedWorkloadLog;
        client->progress_data = &downloadLimit;
        apiClient_invoke(client,
                         requestPath.c_str(),
                         nullptr,
                         nullptr,
                         nullptr,
                         acceptedTypes,
                         nullptr,
                         nullptr,
                         0,
                         "GET");
        client->progress_func = previousProgressFunction;
        client->progress_data = previousProgressData;
        list_freeList(acceptedTypes);

        truncated = downloadLimit.exceeded;
        std::optional<std::string> content;
        if (client->response_code >= 200 && client->response_code < 300) {
            const size_t receivedBytes = client->dataReceived
                    ? static_cast<size_t>(client->dataReceivedLen)
                    : 0;
            const size_t boundedBytes = std::min(receivedBytes, static_cast<size_t>(maxBytes));
            if (receivedBytes > boundedBytes) truncated = true;
            if (client->dataReceived && boundedBytes > 0) {
                content.emplace(static_cast<const char*>(client->dataReceived), boundedBytes);
            } else {
                content.emplace();
            }
        }
        if (client->dataReceived) {
            free(client->dataReceived);
            client->dataReceived = nullptr;
            client->dataReceivedLen = 0;
        }
        return content;
    }

    std::string trimCopy(const std::string& value) {
        const auto start = value.find_first_not_of(" \t\r\n");
        if (start == std::string::npos) {
            return "";
        }
        const auto end = value.find_last_not_of(" \t\r\n");
        return value.substr(start, end - start + 1);
    }

    // An unset or blank name means the default, never "any name".
    std::string nameFromEnvironment(const char* variable, const std::string& defaultName) {
        const char* value = std::getenv(variable);
        const std::string name = value ? trimCopy(value) : "";
        return name.empty() ? defaultName : name;
    }

    // A limit that cannot be read must not turn into another limit without
    // notice, so a bad value ends the start of the server.
    int refinerMaxReplicasFromEnvironment(int defaultLimit) {
        const char* value = std::getenv("NMC_REFINER_MAX_REPLICAS");
        if (value == nullptr) {
            return defaultLimit;
        }
        const std::string text = trimCopy(value);
        int limit = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), limit);
        if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() || limit < 1) {
            const std::string message =
                "NMC_REFINER_MAX_REPLICAS must be a whole number of at least 1, but it is '" + text + "'.";
            std::cerr << "Error: " << message << std::endl;
            throw std::invalid_argument(message);
        }
        return limit;
    }

    std::string toLowerCopy(std::string value) {
        for (auto& ch : value) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return value;
    }

    bool clusterMatchesFilter(const nlohmann::json& cluster, const std::string& filterName) {
        const std::string needle = toLowerCopy(filterName);
        if (needle.empty()) {
            return true;
        }

        const std::string name = cluster.value("name", "");
        const std::string id = cluster.value("id", "");
        const std::string region = cluster.value("region", "");
        const std::string joined = toLowerCopy(name + " " + id + " " + region);
        return joined.find(needle) != std::string::npos;
    }

    bool jsonLabelEquals(const nlohmann::json& labels, const char* key, const char* expected) {
        return labels.contains(key)
               && labels[key].is_string()
               && labels[key].get<std::string>() == expected;
    }

    bool isKubernetesNodeName(const std::string& name) {
        if (name.empty() || name.size() > 253 || name.front() == '.' || name.back() == '.') return false;
        size_t labelLength = 0;
        char previous = '\0';
        for (const unsigned char ch : name) {
            if (ch == '.') {
                if (labelLength == 0 || labelLength > 63 || previous == '-') return false;
                labelLength = 0;
                previous = '.';
                continue;
            }
            const bool valid = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
            if (!valid || (labelLength == 0 && ch == '-')) return false;
            ++labelLength;
            previous = static_cast<char>(ch);
        }
        return labelLength > 0 && labelLength <= 63 && previous != '-';
    }

    std::optional<int64_t> parseRfc3339EpochMilliseconds(const std::string& value) {
        if (value.size() < 20 || value[4] != '-' || value[7] != '-' || value[10] != 'T'
            || value[13] != ':' || value[16] != ':') return std::nullopt;
        const auto parseDigits = [&value](size_t offset, size_t count) -> std::optional<int> {
            if (offset + count > value.size()) return std::nullopt;
            int result = 0;
            for (size_t index = offset; index < offset + count; ++index) {
                const unsigned char ch = static_cast<unsigned char>(value[index]);
                if (ch < '0' || ch > '9') return std::nullopt;
                result = result * 10 + static_cast<int>(ch - '0');
            }
            return result;
        };
        const auto year = parseDigits(0, 4);
        const auto month = parseDigits(5, 2);
        const auto day = parseDigits(8, 2);
        const auto hour = parseDigits(11, 2);
        const auto minute = parseDigits(14, 2);
        const auto second = parseDigits(17, 2);
        if (!year || !month || !day || !hour || !minute || !second || *month < 1 || *month > 12
            || *day < 1 || *day > 31 || *hour > 23 || *minute > 59 || *second > 60) return std::nullopt;

        size_t position = 19;
        int milliseconds = 0;
        if (position < value.size() && value[position] == '.') {
            ++position;
            int decimalPlaces = 0;
            while (position < value.size() && value[position] >= '0' && value[position] <= '9') {
                if (decimalPlaces < 3) {
                    milliseconds = milliseconds * 10 + (value[position] - '0');
                    ++decimalPlaces;
                }
                ++position;
            }
            if (decimalPlaces == 0) return std::nullopt;
            while (decimalPlaces < 3) {
                milliseconds *= 10;
                ++decimalPlaces;
            }
        }

        int timezoneOffsetSeconds = 0;
        if (position < value.size() && value[position] == 'Z' && position + 1 == value.size()) {
        } else if (position + 6 == value.size()
                   && (value[position] == '+' || value[position] == '-') && value[position + 3] == ':') {
            const auto offsetHours = parseDigits(position + 1, 2);
            const auto offsetMinutes = parseDigits(position + 4, 2);
            if (!offsetHours || !offsetMinutes || *offsetHours > 23 || *offsetMinutes > 59) return std::nullopt;
            timezoneOffsetSeconds = (*offsetHours * 60 + *offsetMinutes) * 60;
            if (value[position] == '-') timezoneOffsetSeconds = -timezoneOffsetSeconds;
        } else {
            return std::nullopt;
        }

        int adjustedYear = *year - (*month <= 2 ? 1 : 0);
        const int era = (adjustedYear >= 0 ? adjustedYear : adjustedYear - 399) / 400;
        const unsigned yearOfEra = static_cast<unsigned>(adjustedYear - era * 400);
        const int monthPrime = *month + (*month > 2 ? -3 : 9);
        const unsigned dayOfYear = static_cast<unsigned>((153 * monthPrime + 2) / 5 + *day - 1);
        const unsigned dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
        const int64_t daysSinceEpoch = static_cast<int64_t>(era) * 146097 + dayOfEra - 719468;
        const int64_t secondsSinceEpoch = daysSinceEpoch * 86400 + *hour * 3600 + *minute * 60 + *second
                                          - timezoneOffsetSeconds;
        return secondsSinceEpoch * 1000 + milliseconds;
    }

    nlohmann::json resourceQuantityMap(const list_t* values) {
        nlohmann::json result = nlohmann::json::object();
        listEntry_t* entry = nullptr;
        list_ForEach(entry, const_cast<list_t*>(values)) {
            const auto* pair = static_cast<const keyValuePair_t*>(entry->data);
            if (!pair || !pair->key || !pair->value) continue;
            result[static_cast<const char*>(pair->key)] = static_cast<const char*>(pair->value);
        }
        return result;
    }

    std::optional<nlohmann::json> findRefinerDeploymentFromList(const nlohmann::json& deploymentList) {
        if (!deploymentList.is_object() || !deploymentList.contains("items") || !deploymentList["items"].is_array()) {
            return std::nullopt;
        }

        for (const auto& item : deploymentList["items"]) {
            if (!item.is_object()) {
                continue;
            }

            const auto metadataIt = item.find("metadata");
            if (metadataIt == item.end() || !metadataIt->is_object()) {
                continue;
            }

            const auto& metadata = *metadataIt;
            const std::string name = metadata.value("name", "");
            if (name == "refiner") {
                return item;
            }

            const auto labelsIt = metadata.find("labels");
            if (labelsIt == metadata.end() || !labelsIt->is_object()) {
                continue;
            }

            const auto& labels = *labelsIt;
            if (jsonLabelEquals(labels, "nmc.neuralmimicry.ai/workload", "refiner")
                || jsonLabelEquals(labels, "app.kubernetes.io/name", "refiner")
                || jsonLabelEquals(labels, "app", "refiner")) {
                return item;
            }
        }

        return std::nullopt;
    }

    std::string extractClusterIdentifierFromRequest(const httplib::Request& req) {
        const auto pathIdIt = req.path_params.find("id");
        if (pathIdIt != req.path_params.end() && !pathIdIt->second.empty()) {
            return pathIdIt->second;
        }
        if (req.matches.size() > 1) {
            return req.matches[1].str();
        }
        return "";
    }

    bool sameClusterRecord(const NMC::Server::Models::K8sCluster& left,
                           const NMC::Server::Models::K8sCluster& right) {
        return left.id == right.id
               && left.name == right.name
               && left.region == right.region
               && left.status == right.status
               && left.is_vcluster == right.is_vcluster
               && left.parent_cluster == right.parent_cluster
               && left.vcluster_namespace == right.vcluster_namespace
               && left.config_id == right.config_id;
    }

    std::string clusterSortKey(const NMC::Server::Models::K8sCluster& cluster) {
        return toLowerCopy(trimCopy(cluster.name)) + "|" +
               toLowerCopy(trimCopy(cluster.id)) + "|" +
               toLowerCopy(trimCopy(cluster.region)) + "|" +
               toLowerCopy(trimCopy(cluster.status)) + "|" +
               (cluster.is_vcluster ? "1" : "0") + "|" +
               toLowerCopy(trimCopy(cluster.parent_cluster)) + "|" +
               toLowerCopy(trimCopy(cluster.vcluster_namespace)) + "|" +
               toLowerCopy(trimCopy(cluster.config_id));
    }

    void sortClusterRegistry(std::vector<NMC::Server::Models::K8sCluster>& clusters) {
        std::sort(clusters.begin(), clusters.end(), [](const auto& left, const auto& right) {
            return clusterSortKey(left) < clusterSortKey(right);
        });
    }

    bool clusterRegistryEqual(const std::vector<NMC::Server::Models::K8sCluster>& left,
                              const std::vector<NMC::Server::Models::K8sCluster>& right) {
        if (left.size() != right.size()) {
            return false;
        }
        std::vector<NMC::Server::Models::K8sCluster> sortedLeft = left;
        std::vector<NMC::Server::Models::K8sCluster> sortedRight = right;
        sortClusterRegistry(sortedLeft);
        sortClusterRegistry(sortedRight);
        for (size_t index = 0; index < sortedLeft.size(); ++index) {
            if (!sameClusterRecord(sortedLeft[index], sortedRight[index])) {
                return false;
            }
        }
        return true;
    }

    bool clusterMatchesIdentifier(const NMC::Server::Models::K8sCluster& cluster, const std::string& identifier) {
        const std::string normalizedIdentifier = toLowerCopy(trimCopy(identifier));
        if (normalizedIdentifier.empty()) {
            return false;
        }
        return (!trimCopy(cluster.id).empty() && toLowerCopy(trimCopy(cluster.id)) == normalizedIdentifier)
               || (!trimCopy(cluster.name).empty() && toLowerCopy(trimCopy(cluster.name)) == normalizedIdentifier);
    }

    bool upsertClusterRecord(std::vector<NMC::Server::Models::K8sCluster>& clusters,
                             const NMC::Server::Models::K8sCluster& cluster) {
        const std::string normalizedId = toLowerCopy(trimCopy(cluster.id));
        const std::string normalizedName = toLowerCopy(trimCopy(cluster.name));
        if (normalizedId.empty() && normalizedName.empty()) {
            return false;
        }

        auto existing = std::find_if(clusters.begin(), clusters.end(), [&](const auto& candidate) {
            const std::string candidateId = toLowerCopy(trimCopy(candidate.id));
            const std::string candidateName = toLowerCopy(trimCopy(candidate.name));
            return (!normalizedId.empty() && !candidateId.empty() && candidateId == normalizedId)
                   || (!normalizedName.empty() && !candidateName.empty() && candidateName == normalizedName);
        });
        if (existing == clusters.end()) {
            clusters.push_back(cluster);
            return true;
        }
        if (sameClusterRecord(*existing, cluster)) {
            return false;
        }
        *existing = cluster;
        return true;
    }

    bool removeClusterRecord(std::vector<NMC::Server::Models::K8sCluster>& clusters, const std::string& identifier) {
        auto newEnd = std::remove_if(clusters.begin(), clusters.end(), [&](const auto& cluster) {
            return clusterMatchesIdentifier(cluster, identifier);
        });
        if (newEnd == clusters.end()) {
            return false;
        }
        clusters.erase(newEnd, clusters.end());
        return true;
    }

    bool replaceClusterRegistry(std::vector<NMC::Server::Models::K8sCluster>& clusters,
                                std::vector<NMC::Server::Models::K8sCluster> replacement) {
        sortClusterRegistry(replacement);
        if (clusterRegistryEqual(clusters, replacement)) {
            return false;
        }
        clusters = std::move(replacement);
        return true;
    }

    bool isLocalClusterIdentifier(const std::string& identifier) {
        const std::string normalized = toLowerCopy(identifier);
        return normalized == "refiner-local"
               || normalized == "k8s-local-refiner"
               || normalized == "local-refiner";
    }

    void addUniqueIp(std::vector<std::string>& ips, const std::string& ipOrHost) {
        if (ipOrHost.empty() || ipOrHost == "None") {
            return;
        }
        if (std::find(ips.begin(), ips.end(), ipOrHost) == ips.end()) {
            ips.push_back(ipOrHost);
        }
    }

    void addUniquePort(std::vector<int>& ports, int port) {
        if (port <= 0) {
            return;
        }
        if (std::find(ports.begin(), ports.end(), port) == ports.end()) {
            ports.push_back(port);
        }
    }

    bool parseIntegerPort(const std::string& value, int& parsedPort) {
        if (value.empty()) {
            return false;
        }

        for (const char ch : value) {
            if (!std::isdigit(static_cast<unsigned char>(ch))) {
                return false;
            }
        }

        try {
            parsedPort = std::stoi(value);
            return parsedPort > 0;
        } catch (const std::exception&) {
            return false;
        }
    }

    std::pair<std::string, int> extractHostAndPortFromEndpoint(const std::string& endpoint) {
        if (endpoint.empty()) {
            return {"", -1};
        }

        std::string hostPort = endpoint;
        const std::size_t schemePos = hostPort.find("://");
        if (schemePos != std::string::npos) {
            hostPort = hostPort.substr(schemePos + 3);
        }

        const std::size_t slashPos = hostPort.find('/');
        if (slashPos != std::string::npos) {
            hostPort = hostPort.substr(0, slashPos);
        }

        if (hostPort.empty()) {
            return {"", -1};
        }

        if (hostPort.front() == '[') { // IPv6 literal form: [::1]:6443
            const std::size_t closeBracket = hostPort.find(']');
            if (closeBracket == std::string::npos) {
                return {"", -1};
            }
            const std::string host = hostPort.substr(1, closeBracket - 1);
            int port = -1;
            if (closeBracket + 2 <= hostPort.size() && hostPort.size() > closeBracket + 1 && hostPort[closeBracket + 1] == ':') {
                const std::string portText = hostPort.substr(closeBracket + 2);
                int parsed = -1;
                if (parseIntegerPort(portText, parsed)) {
                    port = parsed;
                }
            }
            return {host, port};
        }

        const std::size_t firstColon = hostPort.find(':');
        const std::size_t lastColon = hostPort.rfind(':');
        if (firstColon != std::string::npos && firstColon == lastColon) {
            const std::string host = hostPort.substr(0, lastColon);
            const std::string portText = hostPort.substr(lastColon + 1);
            int port = -1;
            int parsed = -1;
            if (parseIntegerPort(portText, parsed)) {
                port = parsed;
            }
            return {host, port};
        }

        return {hostPort, -1};
    }

    std::optional<nlohmann::json> findDeploymentByNameFromList(
            const nlohmann::json& deploymentList,
            const std::string& deploymentName
    ) {
        if (!deploymentList.is_object() || !deploymentList.contains("items") || !deploymentList["items"].is_array()) {
            return std::nullopt;
        }
        for (const auto& item : deploymentList["items"]) {
            if (!item.is_object()) {
                continue;
            }
            if (!item.contains("metadata") || !item["metadata"].is_object()) {
                continue;
            }
            const auto& metadata = item["metadata"];
            if (metadata.value("name", "") == deploymentName) {
                return item;
            }
        }
        return std::nullopt;
    }

    std::optional<nlohmann::json> resolveRefinerDeployment(
            genericClient_t* deploymentClient,
            const std::string& namespaceName,
            const std::string& deploymentName
    ) {
        if (!deploymentClient || namespaceName.empty() || deploymentName.empty()) {
            return std::nullopt;
        }
        char* deploymentRaw = Generic_readNamespacedResource(
                deploymentClient,
                (char*)namespaceName.c_str(),
                (char*)deploymentName.c_str()
        );
        char* deploymentListRaw = nullptr;
        std::optional<nlohmann::json> deploymentJson;
        try {
            if (deploymentRaw) {
                deploymentJson = nlohmann::json::parse(deploymentRaw);
            } else {
                deploymentListRaw = Generic_listNamespaced(deploymentClient, (char*)namespaceName.c_str());
                if (deploymentListRaw) {
                    const auto deploymentListJson = nlohmann::json::parse(deploymentListRaw);
                    deploymentJson = findDeploymentByNameFromList(deploymentListJson, deploymentName);
                    if (!deploymentJson) {
                        deploymentJson = findRefinerDeploymentFromList(deploymentListJson);
                    }
                }
            }
        } catch (const std::exception&) {
            deploymentJson = std::nullopt;
        }
        if (deploymentRaw) {
            free(deploymentRaw);
        }
        if (deploymentListRaw) {
            free(deploymentListRaw);
        }
        return deploymentJson;
    }

    bool isDeploymentNamed(
            const nlohmann::json& deployment,
            const std::string& namespaceName,
            const std::string& deploymentName
    ) {
        if (!deployment.is_object() || !deployment.contains("metadata") || !deployment["metadata"].is_object()) {
            return false;
        }
        const auto& metadata = deployment["metadata"];
        return metadata.value("namespace", "") == namespaceName && metadata.value("name", "") == deploymentName;
    }

    // Kubernetes names the cause of a refusal in one word, for example
    // "Forbidden". Its free text stays out of the answer.
    std::string kubernetesRefusalReason(const char* body) {
        const auto status = nlohmann::json::parse(body ? body : "", nullptr, false);
        if (!status.is_object() || !status.contains("reason") || !status["reason"].is_string()) {
            return "";
        }
        const std::string reason = status["reason"].get<std::string>();
        const bool oneWord = !reason.empty() && reason.size() <= 64
                && std::all_of(reason.begin(), reason.end(), [](unsigned char ch) { return std::isalpha(ch) != 0; });
        return oneWord ? reason : "";
    }

    std::optional<std::int64_t> wantedReplicas(const nlohmann::json& deployment) {
        if (!deployment.contains("spec") || !deployment["spec"].is_object()
                || !deployment["spec"].contains("replicas") || !deployment["spec"]["replicas"].is_number_integer()) {
            return std::nullopt;
        }
        return deployment["spec"]["replicas"].get<std::int64_t>();
    }

    nlohmann::json refinerDeploymentSummary(
            const nlohmann::json& deploymentJson,
            const std::string& fallbackNamespace,
            const std::string& fallbackDeployment
    ) {
        int desiredReplicas = 0;
        int readyReplicas = 0;
        int availableReplicas = 0;
        std::string namespaceName = fallbackNamespace;
        std::string deploymentName = fallbackDeployment;
        if (deploymentJson.contains("metadata") && deploymentJson["metadata"].is_object()) {
            const auto& metadata = deploymentJson["metadata"];
            namespaceName = metadata.value("namespace", namespaceName);
            deploymentName = metadata.value("name", deploymentName);
        }
        if (deploymentJson.contains("spec") && deploymentJson["spec"].is_object()) {
            desiredReplicas = deploymentJson["spec"].value("replicas", 0);
        }
        if (deploymentJson.contains("status") && deploymentJson["status"].is_object()) {
            readyReplicas = deploymentJson["status"].value("readyReplicas", 0);
            availableReplicas = deploymentJson["status"].value("availableReplicas", 0);
        }

        bool healthy = false;
        std::string status = "Pending";
        if (desiredReplicas <= 0) {
            status = "Suspended";
            healthy = true;
        } else if (readyReplicas >= desiredReplicas && availableReplicas >= desiredReplicas) {
            status = "Running";
            healthy = true;
        } else if (readyReplicas > 0 || availableReplicas > 0) {
            status = "Degraded";
        }

        return {
                {"observed", true},
                {"healthy", healthy},
                {"status", status},
                {"namespace", namespaceName},
                {"deployment", deploymentName},
                {"desired_replicas", desiredReplicas},
                {"ready_replicas", readyReplicas},
                {"available_replicas", availableReplicas}
        };
    }
} // namespace

namespace NMC {
    namespace Server {

        KubernetesCallScope::KubernetesCallScope(std::recursive_mutex& mutex, apiClient_t* client, int seconds)
            : lock_(mutex), client_(client) {
            if (client_ == nullptr || client_->progress_func == &KubernetesCallScope::abortAfterDeadline) {
                return; // no client, or an outer scope on this thread already set the deadline
            }
            previousFunc_ = client_->progress_func;
            previousData_ = client_->progress_data;
            deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, seconds));
            client_->progress_func = &KubernetesCallScope::abortAfterDeadline;
            client_->progress_data = this;
            installed_ = true;
        }

        KubernetesCallScope::~KubernetesCallScope() {
            if (installed_) {
                client_->progress_func = previousFunc_;
                client_->progress_data = previousData_;
            }
        }

        int KubernetesCallScope::abortAfterDeadline(void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
            const auto* scope = static_cast<const KubernetesCallScope*>(data);
            return scope != nullptr && std::chrono::steady_clock::now() >= scope->deadline_ ? 1 : 0;
        }

        K8sHandlers::K8sHandlers(
                const std::string& api_server_url,
                const std::string &kubeconfig_path,
                std::mutex &mutex_ref,
                std::vector<Models::K8sCluster>& k8s_clusters_ref,
                std::unordered_map<std::string, Models::VClusterConfig>& vcluster_configs_ref,
                std::function<void(httplib::Response&, const Models::CloudResponse&)> send_json_cb,
                std::function<void(httplib::Response&, int, const std::string&)> send_error_cb,
                std::function<void(int64_t)> state_snapshot_cb
        ) :
        dataMutex(mutex_ref),
        k8sClustersRef(k8s_clusters_ref),
        vclusterConfigsRef(vcluster_configs_ref),
        sendJsonResponse(send_json_cb),
        sendErrorResponse(send_error_cb),
        scheduleStateSnapshot(std::move(state_snapshot_cb)),
        apiClient(nullptr), // Initialize to nullptr
        basePath(nullptr),
        sslConfig(nullptr),
        apiKeys(nullptr)
        {
            if (const char* timeoutValue = std::getenv("NMC_K8S_REQUEST_TIMEOUT_SECONDS")) {
                char* end = nullptr;
                const long parsed = std::strtol(timeoutValue, &end, 10);
                if (end != timeoutValue && end != nullptr && *end == '\0' && parsed >= 1 && parsed <= 600) {
                    kubernetesRequestTimeoutSeconds = static_cast<int>(parsed);
                } else {
                    std::cerr << "Warning: NMC_K8S_REQUEST_TIMEOUT_SECONDS must be 1-600; using "
                              << kubernetesRequestTimeoutSeconds << " s." << std::endl;
                }
            }
            const char* recoveryClusterId = std::getenv("NMC_K8S_CLUSTER_ID");
            if (recoveryClusterId) {
                activeRecoveryClusterId = recoveryClusterId;
            }
            const char* recoveryEnabledValue = std::getenv("NMC_RECOVERY_ENABLED");
            if (recoveryEnabledValue) {
                const std::string normalisedRecoveryEnabled = toLowerCopy(trimCopy(recoveryEnabledValue));
                recoveryEnabled = normalisedRecoveryEnabled == "true" || normalisedRecoveryEnabled == "1";
                if (!normalisedRecoveryEnabled.empty()
                        && normalisedRecoveryEnabled != "true"
                        && normalisedRecoveryEnabled != "1"
                        && normalisedRecoveryEnabled != "false"
                        && normalisedRecoveryEnabled != "0") {
                    std::cerr << "Warning: NMC_RECOVERY_ENABLED has an invalid value; workload recovery remains disabled." << std::endl;
                }
            }
            const char* imageRolloutEnabledValue = std::getenv("NMC_K8S_IMAGE_ROLLOUT_ENABLED");
            if (imageRolloutEnabledValue) {
                const std::string normalisedImageRolloutEnabled = toLowerCopy(trimCopy(imageRolloutEnabledValue));
                imageRolloutEnabled = normalisedImageRolloutEnabled == "true" || normalisedImageRolloutEnabled == "1";
                if (!normalisedImageRolloutEnabled.empty()
                        && normalisedImageRolloutEnabled != "true"
                        && normalisedImageRolloutEnabled != "1"
                        && normalisedImageRolloutEnabled != "false"
                        && normalisedImageRolloutEnabled != "0") {
                    std::cerr << "Warning: NMC_K8S_IMAGE_ROLLOUT_ENABLED has an invalid value; image rollouts remain disabled." << std::endl;
                }
            }
            const char *octobotConfigurationEnabledValue =
                std::getenv("NMC_K8S_OCTOBOT_CONFIGURATION_ENABLED");
            if (octobotConfigurationEnabledValue) {
              const std::string normalisedOctobotConfigurationEnabled =
                  toLowerCopy(trimCopy(octobotConfigurationEnabledValue));
              octobotConfigurationEnabled =
                  normalisedOctobotConfigurationEnabled == "true" ||
                  normalisedOctobotConfigurationEnabled == "1";
              if (!normalisedOctobotConfigurationEnabled.empty() &&
                  normalisedOctobotConfigurationEnabled != "true" &&
                  normalisedOctobotConfigurationEnabled != "1" &&
                  normalisedOctobotConfigurationEnabled != "false" &&
                  normalisedOctobotConfigurationEnabled != "0") {
                std::cerr
                    << "Warning: NMC_K8S_OCTOBOT_CONFIGURATION_ENABLED has an "
                       "invalid value; OctoBot configuration remains disabled."
                    << std::endl;
              }
            }
            refinerNamespace = nameFromEnvironment("NMC_REFINER_NAMESPACE", refinerNamespace);
            refinerDeployment = nameFromEnvironment("NMC_REFINER_DEPLOYMENT", refinerDeployment);
            refinerMaxReplicas = refinerMaxReplicasFromEnvironment(refinerMaxReplicas);
            // Initialize Kubernetes C client
            int rc = 0;
            if (!kubeconfig_path.empty()) {
              // Set KUBECONFIG env var for load_kube_config if a specific path
              // is given
              setenv("KUBECONFIG", kubeconfig_path.c_str(), 1);
            }

            // Load configuration from kubeconfig file or default locations
            rc = load_kube_config(&basePath, &sslConfig, &apiKeys, nullptr);
            const bool kubeconfigLoaded = rc == 0;
            if (rc != 0) {
                // Fallback to direct API server URL if kubeconfig loading fails,
                // this would require manual auth token handling (not shown here for brevity)
                std::cerr << "Warning: Cannot load kubernetes configuration from kubeconfig. Attempting direct connection." << std::endl;
                basePath = strdup(api_server_url.c_str());
                sslConfig = sslConfig_create(NULL, NULL, NULL, 0); // Basic SSL config, unsafe without proper certs
                // For a real scenario, you'd need to set up authToken for direct connection.
                // For this example, if kubeconfig fails, direct connection might not be fully functional without more setup.
            }

            // Create API client with the loaded configuration
            apiClient = apiClient_create_with_base_path(basePath, sslConfig, apiKeys);
            if (!apiClient) {
                std::cerr << "Error: Cannot create a kubernetes client." << std::endl;
                // You might want to throw an exception or set an internal error state here
            } else {
                recoveryClientReady = kubeconfigLoaded;
                std::cout << "Kubernetes API client initialized successfully for server: " << (basePath ? basePath : "unknown") << std::endl;
            }
            if (kubeconfigLoaded) {
                const int logsConfigResult = load_kube_config(
                        &workloadLogsBasePath,
                        &workloadLogsSslConfig,
                        &workloadLogsApiKeys,
                        nullptr);
                if (logsConfigResult == 0) {
                    workloadLogsApiClient = apiClient_create_with_base_path(
                            workloadLogsBasePath,
                            workloadLogsSslConfig,
                            workloadLogsApiKeys);
                }
                if (!workloadLogsApiClient) {
                    if (workloadLogsBasePath || workloadLogsSslConfig || workloadLogsApiKeys) {
                        free_client_config(workloadLogsBasePath, workloadLogsSslConfig, workloadLogsApiKeys);
                        workloadLogsBasePath = nullptr;
                        workloadLogsSslConfig = nullptr;
                        workloadLogsApiKeys = nullptr;
                    }
                    std::cerr << "Warning: Cannot initialize the isolated Kubernetes client for workload logs." << std::endl;
                }
            }
        }

        K8sHandlers::~K8sHandlers() {
            if (workloadLogsApiClient) {
                apiClient_free(workloadLogsApiClient);
                workloadLogsApiClient = nullptr;
            }
            if (workloadLogsBasePath || workloadLogsSslConfig || workloadLogsApiKeys) {
                free_client_config(workloadLogsBasePath, workloadLogsSslConfig, workloadLogsApiKeys);
                workloadLogsBasePath = nullptr;
                workloadLogsSslConfig = nullptr;
                workloadLogsApiKeys = nullptr;
            }
            if (apiClient) {
                apiClient_free(apiClient);
                apiClient = nullptr;
            }
            // Free the configuration loaded by load_kube_config or manually allocated
            if (basePath || sslConfig || apiKeys) {
                free_client_config(basePath, sslConfig, apiKeys);
                basePath = nullptr;
                sslConfig = nullptr;
                apiKeys = nullptr;
            }
        }

        // Helper to get a generic client for a specific CRD
        genericClient_t* K8sHandlers::getGenericClient(
                const std::string& group,
                const std::string& version,
                const std::string& plural
        ) {
            if (!apiClient)
                throw std::runtime_error("K8s API client not initialized");
            return genericClient_create(
                    apiClient,
                    (char*)group.c_str(),
                    (char*)version.c_str(),
                    (char*)plural.c_str()
            );
        }

        std::optional<nlohmann::json> K8sHandlers::readNamespacedResource(
                const std::string& group,
                const std::string& version,
                const std::string& plural,
                const std::string& namespaceName,
                const std::string& resourceName
        ) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            if (namespaceName.empty() || resourceName.empty()) {
                return std::nullopt;
            }

            genericClient_t* genericClient = nullptr;
            char* rawObject = nullptr;
            std::optional<nlohmann::json> result = std::nullopt;
            try {
                genericClient = getGenericClient(group, version, plural);
                rawObject = Generic_readNamespacedResource(
                        genericClient,
                        (char*)namespaceName.c_str(),
                        (char*)resourceName.c_str()
                );
                if (!rawObject) {
                    result = std::nullopt;
                } else {
                    result = nlohmann::json::parse(rawObject);
                }
            } catch (const std::exception&) {
                result = std::nullopt;
            }
            if (rawObject) {
                free(rawObject);
            }
            if (genericClient) {
                genericClient_free(genericClient);
            }
            return result;
        }

        std::optional<nlohmann::json> K8sHandlers::listNamespacedResources(
                const std::string& group,
                const std::string& version,
                const std::string& plural,
                const std::string& namespaceName
        ) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            if (namespaceName.empty()) {
                return std::nullopt;
            }

            genericClient_t* genericClient = nullptr;
            char* rawList = nullptr;
            std::optional<nlohmann::json> result = std::nullopt;
            try {
                genericClient = getGenericClient(group, version, plural);
                rawList = Generic_listNamespaced(genericClient, (char*)namespaceName.c_str());
                if (!rawList) {
                    result = std::nullopt;
                } else {
                    result = nlohmann::json::parse(rawList);
                }
            } catch (const std::exception&) {
                result = std::nullopt;
            }
            if (rawList) {
                free(rawList);
            }
            if (genericClient) {
                genericClient_free(genericClient);
            }
            return result;
        }

        std::optional<std::string> K8sHandlers::deploymentLabelSelector(
                const nlohmann::json& deployment) const {
            const auto spec = deployment.value("spec", nlohmann::json::object());
            const auto selector = spec.value("selector", nlohmann::json::object());
            const auto expressions = selector.value("matchExpressions", nlohmann::json::array());
            if (!expressions.is_array() || !expressions.empty()) {
                return std::nullopt;
            }
            const auto labels = selector.value("matchLabels", nlohmann::json::object());
            if (!labels.is_object() || labels.empty()) {
                return std::nullopt;
            }

            std::string labelSelector;
            for (auto it = labels.begin(); it != labels.end(); ++it) {
                const std::string key = it.key();
                if (!it.value().is_string() || key.empty() || key.size() > 317
                        || key.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._/")
                                != std::string::npos) {
                    return std::nullopt;
                }
                const std::string value = it.value().get<std::string>();
                if (value.size() > 63
                        || value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._")
                                != std::string::npos) {
                    return std::nullopt;
                }
                if (!labelSelector.empty()) labelSelector += ",";
                labelSelector += key + "=" + value;
            }
            return labelSelector;
        }

        std::optional<nlohmann::json> K8sHandlers::listWorkloadPods(
                const std::string& namespaceName,
                const std::string& labelSelector,
                int limit,
                long& responseStatus) {
            std::lock_guard<std::recursive_mutex> clientLock(workloadLogsClientMutex);
            responseStatus = 0;
            if (!workloadLogsApiClient || namespaceName.empty() || namespaceName.size() > 63
                    || namespaceName.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")
                            != std::string::npos
                    || labelSelector.empty() || limit < 1 || limit > 1000) {
                return std::nullopt;
            }

            list_t* queryParameters = list_createList();
            if (!queryParameters) return std::nullopt;
            const auto addQueryParameter = [queryParameters](const char* name,
                                                              const std::string& value) {
                char* key = strdup(name);
                char* parameterValue = strdup(value.c_str());
                if (!key || !parameterValue) {
                    free(key);
                    free(parameterValue);
                    return false;
                }
                keyValuePair_t* pair = keyValuePair_create(key, parameterValue);
                if (!pair) {
                    free(key);
                    free(parameterValue);
                    return false;
                }
                list_addElement(queryParameters, pair);
                return true;
            };

            const bool parametersReady = addQueryParameter("labelSelector", labelSelector)
                    && addQueryParameter("limit", std::to_string(limit));
            if (!parametersReady) {
                listEntry_t* entry = nullptr;
                list_ForEach(entry, queryParameters) {
                    auto* pair = static_cast<keyValuePair_t*>(entry->data);
                    if (!pair) continue;
                    free(pair->key);
                    free(pair->value);
                    keyValuePair_free(pair);
                }
                list_freeList(queryParameters);
                return std::nullopt;
            }

            if (workloadLogsApiClient->dataReceived) {
                free(workloadLogsApiClient->dataReceived);
                workloadLogsApiClient->dataReceived = nullptr;
                workloadLogsApiClient->dataReceivedLen = 0;
            }
            const std::string path = "/api/v1/namespaces/" + namespaceName + "/pods";
            const auto previousProgress = workloadLogsApiClient->progress_func;
            void* const previousProgressData = workloadLogsApiClient->progress_data;
            curl_off_t responseLimit = maxBoundedPodListBytes;
            workloadLogsApiClient->progress_func = abortOversizedPodList;
            workloadLogsApiClient->progress_data = &responseLimit;
            workloadLogsApiClient->response_code = 0;
            apiClient_invoke(workloadLogsApiClient, path.c_str(), queryParameters,
                             nullptr, nullptr, nullptr, nullptr, nullptr, 0, "GET");
            responseStatus = workloadLogsApiClient->response_code;
            workloadLogsApiClient->progress_func = previousProgress;
            workloadLogsApiClient->progress_data = previousProgressData;

            std::optional<nlohmann::json> result;
            if (responseStatus >= 200 && responseStatus < 300
                    && workloadLogsApiClient->dataReceived
                    && workloadLogsApiClient->dataReceivedLen >= 0) {
                const std::string responseBody(
                        static_cast<const char*>(workloadLogsApiClient->dataReceived),
                        static_cast<size_t>(workloadLogsApiClient->dataReceivedLen));
                try {
                    auto parsed = nlohmann::json::parse(responseBody);
                    if (parsed.is_object() && parsed.contains("items") && parsed["items"].is_array()) {
                        result = std::move(parsed);
                    }
                } catch (const nlohmann::json::parse_error&) {
                    result = std::nullopt;
                }
            }
            if (workloadLogsApiClient->dataReceived) {
                free(workloadLogsApiClient->dataReceived);
                workloadLogsApiClient->dataReceived = nullptr;
                workloadLogsApiClient->dataReceivedLen = 0;
            }

            listEntry_t* entry = nullptr;
            list_ForEach(entry, queryParameters) {
                auto* pair = static_cast<keyValuePair_t*>(entry->data);
                if (!pair) continue;
                free(pair->key);
                free(pair->value);
                keyValuePair_free(pair);
            }
            list_freeList(queryParameters);
            return result;
        }


        // A very simplified example of converting a K8s object to our internal model.
        // This assumes a CRD structure that includes 'metadata.name', 'metadata.uid',
        // and 'spec.region' (or label 'region'), and 'status.state'.
        std::optional<Models::K8sCluster> K8sHandlers::parseKubernetesObjectToK8sCluster(const nlohmann::json& k8sObject) {
            if (k8sObject.contains("metadata") && k8sObject["metadata"].contains("name")) {
                Models::K8sCluster cluster;
                cluster.id = k8sObject["metadata"].value("uid", "unknown");
                cluster.name = k8sObject["metadata"].value("name", "unknown");
                cluster.is_vcluster = false;
                cluster.parent_cluster.clear();
                cluster.vcluster_namespace.clear();
                cluster.config_id.clear();

                // Try to get region from spec.region or metadata.labels.region
                if (k8sObject.contains("spec") && k8sObject["spec"].contains("region")) {
                    cluster.region = k8sObject["spec"].value("region", "unknown");
                } else if (k8sObject.contains("metadata") && k8sObject["metadata"].contains("labels") && k8sObject["metadata"]["labels"].contains("region")) {
                    cluster.region = k8sObject["metadata"]["labels"].value("region", "unknown");
                } else {
                    cluster.region = "unknown";
                }

                // Determine status from status.state or conditions
                if (k8sObject.contains("status") && k8sObject["status"].contains("state")) {
                    cluster.status = k8sObject["status"].value("state", "Unknown");
                } else if (k8sObject.contains("spec") && k8sObject["spec"].contains("state")) {
                    cluster.status = k8sObject["spec"].value("state", "Unknown");
                } else if (k8sObject.contains("status") && k8sObject["status"].contains("conditions") && k8sObject["status"]["conditions"].is_array()) {
                    for (const auto& condition : k8sObject["status"]["conditions"]) {
                        if (condition.value("type", "") == "Ready" && condition.value("status", "") == "True") {
                            cluster.status = "Running";
                            break;
                        } else if (condition.value("type", "") == "Suspended" && condition.value("status", "") == "True") {
                            cluster.status = "Suspended";
                            break;
                        }
                    }
                }
                if (cluster.status.empty()) { // Default if no specific status found
                    cluster.status = "Unknown";
                }
                return cluster;
            }
            return std::nullopt;
        }

        void K8sHandlers::handleCreateK8sCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                auto json_body = nlohmann::json::parse(req.body);
                std::string name = json_body.value("name", "");
                std::string region = json_body.value("region", "");

                if (name.empty() || region.empty()) {
                    return sendErrorResponse(res, 400, "Missing required parameters: name or region.");
                }

                genericClient_t *genericClient = getGenericClient(K8S_CLUSTER_CRD_GROUP, K8S_CLUSTER_CRD_VERSION, K8S_CLUSTER_CRD_PLURAL);
                if (!genericClient) {
                    return sendErrorResponse(res, 500, "Failed to create generic Kubernetes client.");
                }

                // Construct the Kubernetes object for the CRD
                nlohmann::json k8sObject = {
                        {"apiVersion", K8S_CLUSTER_CRD_GROUP + "/" + K8S_CLUSTER_CRD_VERSION},
                        {"kind", "K8sCluster"}, // Assuming Kind is K8sCluster
                        {"metadata", {{"name", name}}},
                        {"spec", {{"region", region}, {"state", "Running"}}} // Initial state
                };

                char *created_object_str = Generic_createNamespacedResource(
                        genericClient,
                        (char*)"default", // Assuming namespace 'default' for now
                        (char*)k8sObject.dump().c_str()
                );

                if (created_object_str) {
                    auto created_obj = nlohmann::json::parse(created_object_str);
                    if (auto newCluster = parseKubernetesObjectToK8sCluster(created_obj)) {
                        bool snapshotChanged = false;
                        const int64_t mutationTs = static_cast<int64_t>(std::time(nullptr)) * 1000;
                        {
                            std::lock_guard<std::mutex> lock(dataMutex);
                            snapshotChanged = upsertClusterRecord(k8sClustersRef, *newCluster);
                        }
                        Models::CloudResponse apiResponse;
                        apiResponse.success = true;
                        apiResponse.message = "K8s cluster '" + name + "' created successfully.";
                        apiResponse.data = newCluster->toJsonString();
                        sendJsonResponse(res, apiResponse);
                        if (snapshotChanged && scheduleStateSnapshot) {
                            scheduleStateSnapshot(mutationTs);
                        }
                    } else {
                        sendErrorResponse(res, 500, "Failed to parse created Kubernetes object for cluster '" + name + "'.");
                    }
                } else if (apiClient->response_code == 409) {
                    sendErrorResponse(res, 409, "K8s cluster '" + name + "' already exists.");
                } else {
                    std::string error_message = "Failed to create K8s cluster '" + name + "'.";
                    if (apiClient->response_code >= 400) {
                        error_message += " Error code: " + std::to_string(apiClient->response_code);
                    }
                    sendErrorResponse(res, apiClient->response_code, error_message);
                }
                if (created_object_str) free(created_object_str);
                genericClient_free(genericClient);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleDeleteK8sCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing cluster ID.");
                }

                genericClient_t *genericClient = getGenericClient(K8S_CLUSTER_CRD_GROUP, K8S_CLUSTER_CRD_VERSION, K8S_CLUSTER_CRD_PLURAL);
                if (!genericClient) {
                    return sendErrorResponse(res, 500, "Failed to create generic Kubernetes client.");
                }

                char *deleted_object_str = Generic_deleteNamespacedResource(
                        genericClient,
                        (char*)"default", // Assuming namespace 'default'
                        (char*)id.c_str()
                );

                if (deleted_object_str) {
                    bool snapshotChanged = false;
                    const int64_t mutationTs = static_cast<int64_t>(std::time(nullptr)) * 1000;
                    {
                        std::lock_guard<std::mutex> lock(dataMutex);
                        snapshotChanged = removeClusterRecord(k8sClustersRef, id);
                    }
                    // Successfully deleted, parse and send response
                    Models::CloudResponse apiResponse;
                    apiResponse.success = true;
                    apiResponse.message = "K8s cluster '" + id + "' deleted successfully.";
                    apiResponse.data = nlohmann::json::parse(deleted_object_str); // Or just a success message
                    sendJsonResponse(res, apiResponse);
                    if (snapshotChanged && scheduleStateSnapshot) {
                        scheduleStateSnapshot(mutationTs);
                    }
                } else if (apiClient->response_code == 404) {
                    sendErrorResponse(res, 404, "K8s cluster '" + id + "' not found.");
                } else {
                    std::string error_message = "Failed to delete K8s cluster '" + id + "'.";
                    if (apiClient->response_code >= 400) {
                        error_message += " Error code: " + std::to_string(apiClient->response_code);
                    }
                    sendErrorResponse(res, apiClient->response_code, error_message);
                }
                if (deleted_object_str) free(deleted_object_str);
                genericClient_free(genericClient);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetK8sCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing cluster ID.");
                }

                genericClient_t *genericClient = getGenericClient(K8S_CLUSTER_CRD_GROUP, K8S_CLUSTER_CRD_VERSION, K8S_CLUSTER_CRD_PLURAL);
                if (!genericClient) {
                    return sendErrorResponse(res, 500, "Failed to create generic Kubernetes client.");
                }

                char *read_object_str = Generic_readNamespacedResource(
                        genericClient,
                        (char*)"default", // Assuming namespace 'default'
                        (char*)id.c_str()
                );

                if (read_object_str) {
                    auto read_obj = nlohmann::json::parse(read_object_str);
                    if (auto foundCluster = parseKubernetesObjectToK8sCluster(read_obj)) {
                        Models::CloudResponse apiResponse;
                        apiResponse.success = true;
                        apiResponse.message = "K8s cluster '" + id + "' retrieved successfully.";
                        apiResponse.data = foundCluster->toJsonString();
                        sendJsonResponse(res, apiResponse);
                    } else {
                        sendErrorResponse(res, 500, "Failed to parse retrieved Kubernetes object for cluster '" + id + "'.");
                    }
                } else if (apiClient->response_code == 404) {
                    sendErrorResponse(res, 404, "K8s cluster '" + id + "' not found.");
                } else {
                    std::string error_message = "Failed to retrieve K8s cluster '" + id + "'.";
                    if (apiClient->response_code >= 400) {
                        error_message += " Error code: " + std::to_string(apiClient->response_code);
                    }
                    sendErrorResponse(res, apiClient->response_code, error_message);
                }
                if (read_object_str) free(read_object_str);
                genericClient_free(genericClient);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetK8sClusterDetails(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                const std::string identifier = extractClusterIdentifierFromRequest(req);
                if (identifier.empty()) {
                    return sendErrorResponse(res, 400, "Missing cluster identifier.");
                }

                std::vector<std::string> ipsInUse;
                std::vector<int> portsInUse;
                const std::string apiServerEndpoint = basePath ? std::string(basePath) : "";
                const auto [apiServerHost, apiServerPort] = extractHostAndPortFromEndpoint(apiServerEndpoint);
                addUniqueIp(ipsInUse, apiServerHost);
                addUniquePort(portsInUse, apiServerPort);

                if (isLocalClusterIdentifier(identifier)) {
                    int totalNodes = 0;
                    int readyNodes = 0;
                    std::string localRegion = "local";
                    nlohmann::json nodeRows = nlohmann::json::array();

                    if (apiClient) {
                        v1_node_list_t* nodeList = CoreV1API_listNode(
                                apiClient,
                                NULL, // pretty
                                NULL, // allowWatchBookmarks
                                NULL, // continue
                                NULL, // fieldSelector
                                NULL, // labelSelector
                                NULL, // limit
                                NULL, // resourceVersion
                                NULL, // resourceVersionMatch
                                NULL, // sendInitialEvents
                                NULL, // timeoutSeconds
                                NULL  // watch
                        );

                        if (nodeList && nodeList->items) {
                            listEntry_t* nodeEntry = nullptr;
                            list_ForEach(nodeEntry, nodeList->items) {
                                v1_node_t* node = static_cast<v1_node_t*>(nodeEntry->data);
                                if (!node) {
                                    continue;
                                }

                                totalNodes += 1;

                                bool nodeReady = false;
                                nlohmann::json nodeAddresses = nlohmann::json::array();
                                if (node->status && node->status->addresses) {
                                    listEntry_t* addrEntry = nullptr;
                                    list_ForEach(addrEntry, node->status->addresses) {
                                        v1_node_address_t* address = static_cast<v1_node_address_t*>(addrEntry->data);
                                        if (!address || !address->address) {
                                            continue;
                                        }
                                        const std::string addressType = address->type ? std::string(address->type) : "Unknown";
                                        const std::string addressValue = std::string(address->address);
                                        nodeAddresses.push_back({
                                                {"type", addressType},
                                                {"address", addressValue}
                                        });
                                        addUniqueIp(ipsInUse, addressValue);
                                    }
                                }

                                if (node->status && node->status->conditions) {
                                    listEntry_t* condEntry = nullptr;
                                    list_ForEach(condEntry, node->status->conditions) {
                                        v1_node_condition_t* condition = static_cast<v1_node_condition_t*>(condEntry->data);
                                        if (!condition || !condition->type || !condition->status) {
                                            continue;
                                        }
                                        if (std::strcmp(condition->type, "Ready") == 0
                                            && std::strcmp(condition->status, "True") == 0) {
                                            nodeReady = true;
                                            break;
                                        }
                                    }
                                } else {
                                    nodeReady = true;
                                }
                                if (nodeReady) {
                                    readyNodes += 1;
                                }

                                if (localRegion == "local" && node->metadata && node->metadata->labels) {
                                    listEntry_t* labelEntry = nullptr;
                                    list_ForEach(labelEntry, node->metadata->labels) {
                                        keyValuePair_t* kvp = static_cast<keyValuePair_t*>(labelEntry->data);
                                        if (!kvp || !kvp->key || !kvp->value) {
                                            continue;
                                        }
                                        if (std::strcmp(static_cast<const char*>(kvp->key), "topology.kubernetes.io/region") == 0
                                            || std::strcmp(static_cast<const char*>(kvp->key), "failure-domain.beta.kubernetes.io/region") == 0) {
                                            localRegion = static_cast<const char*>(kvp->value);
                                            break;
                                        }
                                    }
                                }

                                const std::string nodeName = (node->metadata && node->metadata->name)
                                                             ? std::string(node->metadata->name)
                                                             : std::string("unknown");
                                nodeRows.push_back({
                                        {"name", nodeName},
                                        {"ready", nodeReady},
                                        {"addresses", nodeAddresses}
                                });
                            }
                        }

                        if (nodeList) {
                            v1_node_list_free(nodeList);
                        }
                    }

                    bool refinerObserved = false;
                    int desiredReplicas = 0;
                    int readyReplicas = 0;
                    int availableReplicas = 0;
                    std::string refinerNamespace = "refiner";
                    std::string refinerDeploymentName = "refiner";

                    genericClient_t* deploymentClient = nullptr;
                    char* deploymentRaw = nullptr;
                    char* deploymentListRaw = nullptr;
                    try {
                        deploymentClient = getGenericClient("apps", "v1", "deployments");
                        if (deploymentClient) {
                            deploymentRaw = Generic_readNamespacedResource(
                                    deploymentClient,
                                    (char*)"refiner",
                                    (char*)"refiner"
                            );

                            std::optional<nlohmann::json> deploymentJson;
                            if (deploymentRaw) {
                                deploymentJson = nlohmann::json::parse(deploymentRaw);
                            } else {
                                deploymentListRaw = Generic_listNamespaced(deploymentClient, (char*)"refiner");
                                if (deploymentListRaw) {
                                    const auto deploymentListJson = nlohmann::json::parse(deploymentListRaw);
                                    deploymentJson = findRefinerDeploymentFromList(deploymentListJson);
                                }
                            }

                            if (deploymentJson && deploymentJson->is_object()) {
                                refinerObserved = true;
                                if (deploymentJson->contains("metadata") && (*deploymentJson)["metadata"].is_object()) {
                                    const auto& metadata = (*deploymentJson)["metadata"];
                                    refinerNamespace = metadata.value("namespace", refinerNamespace);
                                    refinerDeploymentName = metadata.value("name", refinerDeploymentName);
                                }
                                if (deploymentJson->contains("spec") && (*deploymentJson)["spec"].is_object()) {
                                    desiredReplicas = (*deploymentJson)["spec"].value("replicas", 0);
                                }
                                if (deploymentJson->contains("status") && (*deploymentJson)["status"].is_object()) {
                                    readyReplicas = (*deploymentJson)["status"].value("readyReplicas", 0);
                                    availableReplicas = (*deploymentJson)["status"].value("availableReplicas", 0);
                                }
                            }
                        }
                    } catch (const std::exception&) {
                        // Keep fallback behaviour non-fatal when deployment lookup fails.
                    }

                    if (deploymentRaw) {
                        free(deploymentRaw);
                    }
                    if (deploymentListRaw) {
                        free(deploymentListRaw);
                    }
                    if (deploymentClient) {
                        genericClient_free(deploymentClient);
                    }

                    nlohmann::json serviceRows = nlohmann::json::array();
                    if (apiClient) {
                        v1_service_list_t* serviceList = CoreV1API_listNamespacedService(
                                apiClient,
                                (char*)refinerNamespace.c_str(),
                                NULL, // pretty
                                NULL, // allowWatchBookmarks
                                NULL, // continue
                                NULL, // fieldSelector
                                NULL, // labelSelector
                                NULL, // limit
                                NULL, // resourceVersion
                                NULL, // resourceVersionMatch
                                NULL, // sendInitialEvents
                                NULL, // timeoutSeconds
                                NULL  // watch
                        );

                        if (serviceList && serviceList->items) {
                            listEntry_t* serviceEntry = nullptr;
                            list_ForEach(serviceEntry, serviceList->items) {
                                v1_service_t* service = static_cast<v1_service_t*>(serviceEntry->data);
                                if (!service) {
                                    continue;
                                }

                                const std::string serviceName = (service->metadata && service->metadata->name)
                                                                ? std::string(service->metadata->name)
                                                                : std::string("unknown");
                                const std::string serviceNamespace = (service->metadata && service->metadata->_namespace)
                                                                     ? std::string(service->metadata->_namespace)
                                                                     : refinerNamespace;

                                std::string serviceType = "ClusterIP";
                                std::string clusterIp = "";
                                nlohmann::json externalIps = nlohmann::json::array();
                                nlohmann::json loadBalancer = nlohmann::json::array();
                                nlohmann::json portRows = nlohmann::json::array();

                                if (service->spec) {
                                    if (service->spec->type) {
                                        serviceType = service->spec->type;
                                    }
                                    if (service->spec->cluster_ip) {
                                        clusterIp = service->spec->cluster_ip;
                                        addUniqueIp(ipsInUse, clusterIp);
                                    }
                                    if (service->spec->cluster_ips) {
                                        listEntry_t* clusterIpEntry = nullptr;
                                        list_ForEach(clusterIpEntry, service->spec->cluster_ips) {
                                            const char* clusterIpValue = static_cast<const char*>(clusterIpEntry->data);
                                            if (!clusterIpValue) {
                                                continue;
                                            }
                                            addUniqueIp(ipsInUse, clusterIpValue);
                                        }
                                    }
                                    if (service->spec->external_ips) {
                                        listEntry_t* externalIpEntry = nullptr;
                                        list_ForEach(externalIpEntry, service->spec->external_ips) {
                                            const char* externalIp = static_cast<const char*>(externalIpEntry->data);
                                            if (!externalIp) {
                                                continue;
                                            }
                                            externalIps.push_back(externalIp);
                                            addUniqueIp(ipsInUse, externalIp);
                                        }
                                    }
                                    if (service->spec->load_balancer_ip) {
                                        addUniqueIp(ipsInUse, service->spec->load_balancer_ip);
                                    }
                                    if (service->spec->ports) {
                                        listEntry_t* portEntry = nullptr;
                                        list_ForEach(portEntry, service->spec->ports) {
                                            v1_service_port_t* servicePort = static_cast<v1_service_port_t*>(portEntry->data);
                                            if (!servicePort) {
                                                continue;
                                            }
                                            addUniquePort(portsInUse, servicePort->port);
                                            addUniquePort(portsInUse, servicePort->node_port);

                                            nlohmann::json targetPort = nullptr;
                                            if (servicePort->target_port) {
                                                if (servicePort->target_port->type == IOS_DATA_TYPE_INT) {
                                                    targetPort = servicePort->target_port->i;
                                                    addUniquePort(portsInUse, servicePort->target_port->i);
                                                } else if (servicePort->target_port->type == IOS_DATA_TYPE_STRING && servicePort->target_port->s) {
                                                    targetPort = servicePort->target_port->s;
                                                    int parsedTargetPort = -1;
                                                    if (parseIntegerPort(servicePort->target_port->s, parsedTargetPort)) {
                                                        addUniquePort(portsInUse, parsedTargetPort);
                                                    }
                                                }
                                            }

                                            portRows.push_back({
                                                    {"name", servicePort->name ? std::string(servicePort->name) : std::string("")},
                                                    {"protocol", servicePort->protocol ? std::string(servicePort->protocol) : std::string("TCP")},
                                                    {"port", servicePort->port},
                                                    {"target_port", targetPort},
                                                    {"node_port", servicePort->node_port}
                                            });
                                        }
                                    }
                                }

                                if (service->status && service->status->load_balancer && service->status->load_balancer->ingress) {
                                    listEntry_t* ingressEntry = nullptr;
                                    list_ForEach(ingressEntry, service->status->load_balancer->ingress) {
                                        v1_load_balancer_ingress_t* ingress = static_cast<v1_load_balancer_ingress_t*>(ingressEntry->data);
                                        if (!ingress) {
                                            continue;
                                        }
                                        if (ingress->ip) {
                                            loadBalancer.push_back(ingress->ip);
                                            addUniqueIp(ipsInUse, ingress->ip);
                                        } else if (ingress->hostname) {
                                            loadBalancer.push_back(ingress->hostname);
                                            addUniqueIp(ipsInUse, ingress->hostname);
                                        }
                                    }
                                }

                                serviceRows.push_back({
                                        {"name", serviceName},
                                        {"namespace", serviceNamespace},
                                        {"type", serviceType},
                                        {"cluster_ip", clusterIp},
                                        {"external_ips", externalIps},
                                        {"load_balancer", loadBalancer},
                                        {"ports", portRows}
                                });
                            }
                        }

                        if (serviceList) {
                            v1_service_list_free(serviceList);
                        }
                    }

                    bool refinerHealthy = false;
                    std::string localStatus = (totalNodes > 0) ? "Running" : "Unavailable";
                    if (refinerObserved) {
                        if (desiredReplicas <= 0) {
                            localStatus = "Suspended";
                            refinerHealthy = true;
                        } else if (readyReplicas >= desiredReplicas && availableReplicas >= desiredReplicas) {
                            localStatus = "Running";
                            refinerHealthy = true;
                        } else if (readyReplicas > 0 || availableReplicas > 0) {
                            localStatus = "Degraded";
                        } else {
                            localStatus = "Pending";
                        }
                    }

                    std::sort(ipsInUse.begin(), ipsInUse.end());
                    std::sort(portsInUse.begin(), portsInUse.end());

                    Models::CloudResponse apiResponse;
                    apiResponse.success = true;
                    apiResponse.message = "K8s cluster details retrieved.";
                    apiResponse.data = {
                            {"id", "k8s-local-refiner"},
                            {"name", "refiner-local"},
                            {"region", localRegion},
                            {"status", localStatus},
                            {"source", "local-kubeconfig"},
                            {"total_nodes", totalNodes},
                            {"ready_nodes", readyNodes},
                            {"refiner", {
                                                 {"observed", refinerObserved},
                                                 {"healthy", refinerHealthy},
                                                 {"namespace", refinerNamespace},
                                                 {"deployment", refinerDeploymentName},
                                                 {"desired_replicas", desiredReplicas},
                                                 {"ready_replicas", readyReplicas},
                                                 {"available_replicas", availableReplicas}
                                         }},
                            {"networking", {
                                                   {"api_server", apiServerEndpoint},
                                                   {"nodes", nodeRows},
                                                   {"services", serviceRows},
                                                   {"ips_in_use", ipsInUse},
                                                   {"ports_in_use", portsInUse}
                                           }}
                    };
                    return sendJsonResponse(res, apiResponse);
                }

                genericClient_t* genericClient = nullptr;
                char* readObject = nullptr;
                char* listObject = nullptr;
                std::optional<nlohmann::json> resolvedObject;

                try {
                    genericClient = getGenericClient(K8S_CLUSTER_CRD_GROUP, K8S_CLUSTER_CRD_VERSION, K8S_CLUSTER_CRD_PLURAL);
                    if (!genericClient) {
                        return sendErrorResponse(res, 500, "Failed to create generic Kubernetes client.");
                    }

                    readObject = Generic_readNamespacedResource(
                            genericClient,
                            (char*)"default",
                            (char*)identifier.c_str()
                    );
                    if (readObject) {
                        resolvedObject = nlohmann::json::parse(readObject);
                    } else {
                        listObject = Generic_listNamespaced(genericClient, (char*)"default");
                        if (listObject) {
                            const auto listJson = nlohmann::json::parse(listObject);
                            if (listJson.contains("items") && listJson["items"].is_array()) {
                                for (const auto& item : listJson["items"]) {
                                    if (!item.is_object()) {
                                        continue;
                                    }
                                    const auto metadata = item.value("metadata", nlohmann::json::object());
                                    const std::string itemName = metadata.value("name", "");
                                    const std::string itemUid = metadata.value("uid", "");
                                    if (identifier == itemName || identifier == itemUid) {
                                        resolvedObject = item;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                } catch (const std::exception&) {
                    // Handled below via empty `resolvedObject`.
                }

                if (readObject) {
                    free(readObject);
                }
                if (listObject) {
                    free(listObject);
                }
                if (genericClient) {
                    genericClient_free(genericClient);
                }

                if (!resolvedObject) {
                    return sendErrorResponse(res, 404, "K8s cluster '" + identifier + "' not found.");
                }

                const auto cluster = parseKubernetesObjectToK8sCluster(*resolvedObject);
                if (!cluster) {
                    return sendErrorResponse(res, 500, "Failed to parse retrieved Kubernetes object for cluster '" + identifier + "'.");
                }

                nlohmann::json clusterData = cluster->toJsonString();
                std::vector<std::string> endpointCandidates;
                auto captureEndpointCandidate = [&](const nlohmann::json& objectNode, const char* key) {
                    if (objectNode.is_object() && objectNode.contains(key) && objectNode[key].is_string()) {
                        const std::string endpoint = objectNode[key].get<std::string>();
                        if (endpoint.empty()) {
                            return;
                        }
                        if (std::find(endpointCandidates.begin(), endpointCandidates.end(), endpoint) == endpointCandidates.end()) {
                            endpointCandidates.push_back(endpoint);
                        }
                        const auto [host, port] = extractHostAndPortFromEndpoint(endpoint);
                        addUniqueIp(ipsInUse, host);
                        addUniquePort(portsInUse, port);
                    }
                };

                if (resolvedObject->contains("spec")) {
                    const auto& spec = (*resolvedObject)["spec"];
                    captureEndpointCandidate(spec, "endpoint");
                    captureEndpointCandidate(spec, "server");
                    captureEndpointCandidate(spec, "api_server");
                    captureEndpointCandidate(spec, "apiServer");
                    if (spec.is_object() && spec.contains("port") && spec["port"].is_number_integer()) {
                        addUniquePort(portsInUse, spec["port"].get<int>());
                    }
                }
                if (resolvedObject->contains("status")) {
                    const auto& status = (*resolvedObject)["status"];
                    captureEndpointCandidate(status, "endpoint");
                    captureEndpointCandidate(status, "server");
                    captureEndpointCandidate(status, "api_server");
                    captureEndpointCandidate(status, "apiServer");
                    if (status.is_object() && status.contains("port") && status["port"].is_number_integer()) {
                        addUniquePort(portsInUse, status["port"].get<int>());
                    }
                }

                std::sort(ipsInUse.begin(), ipsInUse.end());
                std::sort(portsInUse.begin(), portsInUse.end());

                clusterData["networking"] = {
                        {"api_server", apiServerEndpoint},
                        {"endpoint_candidates", endpointCandidates},
                        {"ips_in_use", ipsInUse},
                        {"ports_in_use", portsInUse}
                };

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "K8s cluster details retrieved.";
                apiResponse.data = clusterData;
                sendJsonResponse(res, apiResponse);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetKubeConfig(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing cluster ID.");
                }

                // In a real scenario, you'd fetch the kubeconfig for the specific cluster 'id'.
                // This is a placeholder that returns a dummy kubeconfig.
                // You might fetch it from a Kubernetes Secret, or a custom resource related to the cluster.

                // For demonstration, let's assume we can read the cluster's CRD to get some info
                // and then construct a mock kubeconfig.
                genericClient_t *genericClient = getGenericClient(K8S_CLUSTER_CRD_GROUP, K8S_CLUSTER_CRD_VERSION, K8S_CLUSTER_CRD_PLURAL);
                if (!genericClient) {
                    return sendErrorResponse(res, 500, "Failed to create generic Kubernetes client.");
                }

                char *cluster_crd_str = Generic_readNamespacedResource(
                        genericClient,
                        (char*)"default", // Assuming namespace 'default'
                        (char*)id.c_str()
                );

                if (cluster_crd_str) {
                    auto cluster_crd_obj = nlohmann::json::parse(cluster_crd_str);
                    std::string cluster_name = cluster_crd_obj["metadata"].value("name", id);
                    std::string api_server_addr = "https://your-cluster-api-server-" + id + ".aarnn.network"; // Mock API server address

                    std::string kubeconfig_content = R"(
apiVersion: v1
clusters:
- cluster:
    certificate-authority-data: <YOUR_CA_DATA>
    server: )" + api_server_addr + R"(
  name: )" + cluster_name + R"(
contexts:
- context:
    cluster: )" + cluster_name + R"(
    user: admin-)" + cluster_name + R"(
  name: )" + cluster_name + R"(
current-context: )" + cluster_name + R"(
kind: Config
preferences: {}
users:
- name: admin-)" + cluster_name + R"(
  user:
    token: <YOUR_AUTH_TOKEN>
)";

                    Models::CloudResponse apiResponse;
                    apiResponse.success = true;
                    apiResponse.message = "Kubeconfig for cluster '" + id + "' retrieved successfully.";
                    apiResponse.data["kubeconfig"] = kubeconfig_content;
                    sendJsonResponse(res, apiResponse);
                } else if (apiClient->response_code == 404) {
                    sendErrorResponse(res, 404, "K8s cluster '" + id + "' not found.");
                } else {
                    std::string error_message = "Failed to retrieve kubeconfig for cluster '" + id + "'.";
                    if (apiClient->response_code >= 400) {
                        error_message += " Error code: " + std::to_string(apiClient->response_code);
                    }
                    sendErrorResponse(res, apiClient->response_code, error_message);
                }
                if (cluster_crd_str) free(cluster_crd_str);
                genericClient_free(genericClient);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleListK8sClusters(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                const std::string filterName = req.get_param_value("filter-name");

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.data = nlohmann::json::object();
                apiResponse.data["clusters"] = nlohmann::json::array();

                std::string crdWarning;

                // Attempt CRD-backed cluster listing first.
                genericClient_t* genericClient = nullptr;
                char* listStr = nullptr;
                try {
                    genericClient = getGenericClient(
                            K8S_CLUSTER_CRD_GROUP,
                            K8S_CLUSTER_CRD_VERSION,
                            K8S_CLUSTER_CRD_PLURAL
                    );
                    if (genericClient) {
                        listStr = Generic_listNamespaced(genericClient, (char*)"default");
                    }

                    if (listStr) {
                        const auto listObject = nlohmann::json::parse(listStr);
                        if (listObject.contains("items") && listObject["items"].is_array()) {
                            for (const auto& item : listObject["items"]) {
                                if (auto cluster = parseKubernetesObjectToK8sCluster(item)) {
                                    nlohmann::json clusterJson = cluster->toJsonString();
                                    clusterJson["status"] = cluster->status;
                                    if (clusterMatchesFilter(clusterJson, filterName)) {
                                        apiResponse.data["clusters"].push_back(clusterJson);
                                    }
                                }
                            }
                        }
                    } else {
                        crdWarning = "K8s CRD listing unavailable from API client; using local cluster fallback.";
                    }
                } catch (const std::exception& e) {
                    crdWarning = "K8s CRD listing failed; using local cluster fallback. Detail: " + std::string(e.what());
                }

                if (listStr) {
                    free(listStr);
                }
                if (genericClient) {
                    genericClient_free(genericClient);
                }

                // Build a local fallback cluster entry using node and Refiner deployment state.
                int totalNodes = 0;
                int readyNodes = 0;
                std::string localRegion = "local";
                if (apiClient) {
                    v1_node_list_t* nodeList = CoreV1API_listNode(
                            apiClient,
                            NULL, // pretty
                            NULL, // allowWatchBookmarks
                            NULL, // continue
                            NULL, // fieldSelector
                            NULL, // labelSelector
                            NULL, // limit
                            NULL, // resourceVersion
                            NULL, // resourceVersionMatch
                            NULL, // sendInitialEvents
                            NULL, // timeoutSeconds
                            NULL  // watch
                    );

                    if (nodeList && nodeList->items) {
                        listEntry_t* nodeEntry = nullptr;
                        list_ForEach(nodeEntry, nodeList->items) {
                            v1_node_t* node = static_cast<v1_node_t*>(nodeEntry->data);
                            if (!node) {
                                continue;
                            }
                            totalNodes += 1;
                            // Conservative fallback: treat listed nodes as usable capacity.
                            readyNodes += 1;

                            if (localRegion == "local" && node->metadata && node->metadata->labels) {
                                listEntry_t* labelEntry = nullptr;
                                list_ForEach(labelEntry, node->metadata->labels) {
                                    keyValuePair_t* kvp = static_cast<keyValuePair_t*>(labelEntry->data);
                                    if (!kvp || !kvp->key || !kvp->value) {
                                        continue;
                                    }
                                    if (std::strcmp(static_cast<const char*>(kvp->key), "topology.kubernetes.io/region") == 0
                                        || std::strcmp(static_cast<const char*>(kvp->key), "failure-domain.beta.kubernetes.io/region") == 0) {
                                        localRegion = static_cast<const char*>(kvp->value);
                                        break;
                                    }
                                }
                            }
                        }
                    }

                    if (nodeList) {
                        v1_node_list_free(nodeList);
                    }
                }

                bool refinerObserved = false;
                int desiredReplicas = 0;
                int readyReplicas = 0;
                int availableReplicas = 0;
                std::string refinerNamespace = "refiner";
                std::string refinerDeploymentName = "refiner";

                genericClient_t* deploymentClient = nullptr;
                char* deploymentRaw = nullptr;
                char* deploymentListRaw = nullptr;
                try {
                    deploymentClient = getGenericClient("apps", "v1", "deployments");
                    if (deploymentClient) {
                        deploymentRaw = Generic_readNamespacedResource(
                                deploymentClient,
                                (char*)"refiner",
                                (char*)"refiner"
                        );

                        std::optional<nlohmann::json> deploymentJson;
                        if (deploymentRaw) {
                            deploymentJson = nlohmann::json::parse(deploymentRaw);
                        } else {
                            deploymentListRaw = Generic_listNamespaced(deploymentClient, (char*)"refiner");
                            if (deploymentListRaw) {
                                const auto deploymentListJson = nlohmann::json::parse(deploymentListRaw);
                                deploymentJson = findRefinerDeploymentFromList(deploymentListJson);
                            }
                        }

                        if (deploymentJson && deploymentJson->is_object()) {
                            refinerObserved = true;
                            if (deploymentJson->contains("metadata") && (*deploymentJson)["metadata"].is_object()) {
                                const auto& metadata = (*deploymentJson)["metadata"];
                                refinerNamespace = metadata.value("namespace", refinerNamespace);
                                refinerDeploymentName = metadata.value("name", refinerDeploymentName);
                            }
                            if (deploymentJson->contains("spec") && (*deploymentJson)["spec"].is_object()) {
                                desiredReplicas = (*deploymentJson)["spec"].value("replicas", 0);
                            }
                            if (deploymentJson->contains("status") && (*deploymentJson)["status"].is_object()) {
                                readyReplicas = (*deploymentJson)["status"].value("readyReplicas", 0);
                                availableReplicas = (*deploymentJson)["status"].value("availableReplicas", 0);
                            }
                        }
                    }
                } catch (const std::exception&) {
                    // Keep fallback behaviour non-fatal when deployment lookup fails.
                }

                if (deploymentRaw) {
                    free(deploymentRaw);
                }
                if (deploymentListRaw) {
                    free(deploymentListRaw);
                }
                if (deploymentClient) {
                    genericClient_free(deploymentClient);
                }

                bool refinerHealthy = false;
                std::string localStatus = (totalNodes > 0) ? "Running" : "Unavailable";
                if (refinerObserved) {
                    if (desiredReplicas <= 0) {
                        localStatus = "Suspended";
                        refinerHealthy = true;
                    } else if (readyReplicas >= desiredReplicas && availableReplicas >= desiredReplicas) {
                        localStatus = "Running";
                        refinerHealthy = true;
                    } else if (readyReplicas > 0 || availableReplicas > 0) {
                        localStatus = "Degraded";
                    } else {
                        localStatus = "Pending";
                    }
                }

                nlohmann::json localCluster = {
                        {"id", "k8s-local-refiner"},
                        {"name", "refiner-local"},
                        {"region", localRegion},
                        {"status", localStatus},
                        {"source", "local-kubeconfig"},
                        {"total_nodes", totalNodes},
                        {"ready_nodes", readyNodes}
                };
                localCluster["refiner"] = {
                        {"observed", refinerObserved},
                        {"healthy", refinerHealthy},
                        {"namespace", refinerNamespace},
                        {"deployment", refinerDeploymentName},
                        {"desired_replicas", desiredReplicas},
                        {"ready_replicas", readyReplicas},
                        {"available_replicas", availableReplicas}
                };

                bool localPresent = false;
                for (const auto& existing : apiResponse.data["clusters"]) {
                    if (existing.is_object() && existing.value("name", "") == localCluster.value("name", "")) {
                        localPresent = true;
                        break;
                    }
                }
                if (!localPresent && clusterMatchesFilter(localCluster, filterName)) {
                    apiResponse.data["clusters"].push_back(localCluster);
                }

                if (apiResponse.data["clusters"].empty() && filterName.empty()) {
                    nlohmann::json unavailable = {
                            {"id", "k8s-unavailable"},
                            {"name", (basePath ? std::string(basePath) : std::string("k8s-local"))},
                            {"region", "local"},
                            {"status", "Unavailable"},
                            {"source", "kubernetes-api"}
                    };
                    apiResponse.data["clusters"].push_back(unavailable);
                    if (crdWarning.empty()) {
                        crdWarning = "K8s cluster CRDs and local node probes were unavailable.";
                    }
                }

                if (!crdWarning.empty()) {
                    apiResponse.data["warning"] = crdWarning;
                }
                apiResponse.message = apiResponse.data["clusters"].empty()
                                      ? "No Kubernetes clusters matched the current query."
                                      : "Successfully listed K8s clusters.";
                bool snapshotChanged = false;
                int64_t mutationTs = 0;
                if (filterName.empty()) {
                    std::vector<Models::K8sCluster> discoveredClusters;
                    for (const auto& clusterPayload : apiResponse.data["clusters"]) {
                        if (!clusterPayload.is_object()) {
                            continue;
                        }
                        Models::K8sCluster cluster = Models::K8sCluster::fromJson(clusterPayload);
                        if (trimCopy(cluster.id).empty() && trimCopy(cluster.name).empty()) {
                            continue;
                        }
                        discoveredClusters.push_back(std::move(cluster));
                    }
                    mutationTs = static_cast<int64_t>(std::time(nullptr)) * 1000;
                    {
                        std::lock_guard<std::mutex> lock(dataMutex);
                        snapshotChanged = replaceClusterRegistry(k8sClustersRef, std::move(discoveredClusters));
                    }
                }
                sendJsonResponse(res, apiResponse);
                if (snapshotChanged && scheduleStateSnapshot) {
                    scheduleStateSnapshot(mutationTs);
                }
            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleListK8sLocations(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                // The CoreV1API functions take the apiClient_t directly.
                if (!apiClient) {
                    return sendErrorResponse(res, 500, "Kubernetes API client not initialized.");
                }

                // List all nodes
                v1_node_list_t *node_list = CoreV1API_listNode(
                        apiClient,
                        NULL, // pretty
                        NULL, // allowWatchBookmarks
                        NULL, // continue
                        NULL, // fieldSelector
                        NULL, // labelSelector
                        NULL, // limit
                        NULL, // resourceVersion
                        NULL, // resourceVersionMatch
                        NULL, // sendInitialEvents
                        NULL, // timeoutSeconds
                        NULL  // watch
                );

                std::vector<std::string> locations;
                if (node_list && node_list->items) {
                    listEntry_t *listEntry = NULL;
                    list_ForEach(listEntry, node_list->items) {
                        v1_node_t *node = (v1_node_t *)listEntry->data;
                        if (node && node->metadata && node->metadata->labels) {
                            // Assuming 'topology.kubernetes.io/region' or similar label defines location
                            listEntry_t *labelEntry = NULL;
                            std::string region_label;
                            list_ForEach(labelEntry, node->metadata->labels) {
                                keyValuePair_t *kvp = (keyValuePair_t *)labelEntry->data;
                                if (kvp && kvp->key && kvp->value &&
                                    (strcmp((char*)kvp->key, "topology.kubernetes.io/region") == 0 ||
                                     strcmp((char*)kvp->key, "failure-domain.beta.kubernetes.io/region") == 0)) {
                                    region_label = (char*)kvp->value;
                                    break;
                                }
                            }
                            if(!region_label.empty()) {
                                locations.push_back(region_label);
                            }
                        }
                    }
                    v1_node_list_free(node_list); // Free the list returned by the API
                }

                // Remove duplicates
                std::sort(locations.begin(), locations.end());
                locations.erase(std::unique(locations.begin(), locations.end()), locations.end());

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "Successfully listed K8s locations (regions).";
                apiResponse.data["locations"] = locations;
                sendJsonResponse(res, apiResponse);

                // FIX: Removed call to CoreV1API_free as the object was not created.

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        // Handler for liveness/readiness probe
        void K8sHandlers::handleK8sHealthCheck(const httplib::Request& req, httplib::Response& res) {
            try {
                // This is a simple health check that returns 200 OK
                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "K8s API server is healthy.";
                sendJsonResponse(res, apiResponse);
            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetNodeResources(const httplib::Request& req, httplib::Response& res) {
            const bool livenessOnly = req.has_param("liveness_only") && req.get_param_value("liveness_only") == "true";
            if (!apiClient) return sendErrorResponse(res, 503, "Kubernetes API client is unavailable.");
            std::unique_lock<std::recursive_mutex> apiClientLock(apiClientMutex, std::defer_lock);
            if (!livenessOnly) apiClientLock.lock();
            // The authenticated configuration is immutable for this handler's
            // lifetime. A private client keeps recovery independent of stalled
            // aggregate metrics calls holding the normal client's mutex.
            const auto releaseClient = [](apiClient_t* client) {
                if (client) { std::free(client->dataReceived); client->dataReceived = nullptr; apiClient_free(client); }
            };
            std::unique_ptr<apiClient_t, decltype(releaseClient)> privateClient(
                    livenessOnly ? apiClient_create_with_base_path(apiClient->basePath, apiClient->sslConfig, apiClient->apiKeys_BearerToken) : nullptr,
                    releaseClient);
            apiClient_t* requestClient = livenessOnly ? privateClient.get() : apiClient;
            ScopedKubernetesDeadline deadline(requestClient, livenessOnly ? 5 : 8);
            try {
                const std::string nodeName = req.has_param("node") ? trimCopy(req.get_param_value("node")) : "";
                if (!isKubernetesNodeName(nodeName)) {
                    return sendErrorResponse(res, 400, "A valid Kubernetes node name is required in the node query parameter.");
                }
                if (!requestClient) {
                    return sendErrorResponse(res, 503, "Kubernetes API client is unavailable.");
                }

                std::unique_ptr<v1_node_t, decltype(&v1_node_free)> node(
                        CoreV1API_readNode(requestClient, const_cast<char*>(nodeName.c_str()), nullptr),
                        &v1_node_free);
                if (!node) {
                    const int statusCode = requestClient->response_code;
                    return sendErrorResponse(
                            res,
                            statusCode >= 400 && statusCode <= 599 ? statusCode : 502,
                            "Kubernetes API could not retrieve the requested node.");
                }

                nlohmann::json ready = nullptr;
                if (node->status && node->status->conditions) {
                    listEntry_t* conditionEntry = nullptr;
                    list_ForEach(conditionEntry, node->status->conditions) {
                        const auto* condition = static_cast<const v1_node_condition_t*>(conditionEntry->data);
                        if (!condition || !condition->type || std::strcmp(condition->type, "Ready") != 0
                            || !condition->status) continue;
                        ready = std::strcmp(condition->status, "True") == 0;
                        break;
                    }
                }

                const int64_t observedAtUnixMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
                nlohmann::json metrics = {
                        {"available", false},
                        {"reason", "metrics_api_unavailable"},
                        {"status_code", nullptr},
                        {"timestamp", nullptr},
                        {"window", nullptr},
                        {"age_seconds", nullptr},
                        {"freshness", "unavailable"},
                        {"freshness_threshold_seconds", 120},
                        {"usage", nullptr}
                };

                std::unique_ptr<genericClient_t, decltype(&genericClient_free)> metricsClient(
                        genericClient_create(requestClient, "metrics.k8s.io", "v1beta1", "nodes"),
                        &genericClient_free);
                if (metricsClient && !livenessOnly) {
                    std::unique_ptr<char, decltype(&std::free)> metricsRaw(
                            Generic_readResource(metricsClient.get(), nodeName.c_str()), &std::free);
                    const int metricsStatusCode = requestClient->response_code;
                    if (metricsStatusCode > 0) metrics["status_code"] = metricsStatusCode;
                    if (metricsRaw) {
                        try {
                            const nlohmann::json payload = nlohmann::json::parse(metricsRaw.get());
                            if (payload.is_object() && payload.contains("usage") && payload["usage"].is_object()) {
                                metrics["available"] = true;
                                metrics["reason"] = nullptr;
                                metrics["timestamp"] = payload.value("timestamp", nlohmann::json(nullptr));
                                metrics["window"] = payload.value("window", nlohmann::json(nullptr));
                                metrics["usage"] = payload["usage"];
                                const auto timestamp = payload.find("timestamp");
                                if (timestamp != payload.end() && timestamp->is_string()) {
                                    const auto timestampMs = parseRfc3339EpochMilliseconds(timestamp->get<std::string>());
                                    if (timestampMs) {
                                        const double ageSeconds = static_cast<double>(observedAtUnixMs - *timestampMs) / 1000.0;
                                        metrics["age_seconds"] = ageSeconds;
                                        metrics["freshness"] = ageSeconds < 0.0
                                                ? "future"
                                                : (ageSeconds <= 120.0 ? "fresh" : "stale");
                                    } else {
                                        metrics["freshness"] = "unknown";
                                    }
                                } else {
                                    metrics["freshness"] = "unknown";
                                }
                            } else {
                                metrics["reason"] = "invalid_metrics_response";
                                metrics["freshness"] = "unknown";
                            }
                        } catch (const nlohmann::json::exception&) {
                            metrics["reason"] = "invalid_metrics_response";
                            metrics["freshness"] = "unknown";
                        }
                    }
                } else {
                    metrics["reason"] = "metrics_client_unavailable";
                }

                // Host recovery must survive Pod eviction and application outages.
                // Query the named node's Lease directly instead of deriving host
                // liveness from the current placement of a Deployment's Pods.
                nlohmann::json lease = {{"available", false}, {"healthy", nullptr},
                                        {"renew_time", nullptr}, {"duration_seconds", nullptr}};
                std::unique_ptr<genericClient_t, decltype(&genericClient_free)> leaseClient(
                        genericClient_create(requestClient, "coordination.k8s.io", "v1", "leases"),
                        &genericClient_free);
                if (leaseClient) {
                    std::unique_ptr<char, decltype(&std::free)> rawLease(
                            Generic_readNamespacedResource(leaseClient.get(),
                                    const_cast<char*>("kube-node-lease"), const_cast<char*>(nodeName.c_str())),
                            &std::free);
                    if (rawLease && requestClient->response_code >= 200 && requestClient->response_code < 300) {
                        const auto document = nlohmann::json::parse(rawLease.get(), nullptr, false);
                        if (document.is_object() && document.value("metadata", nlohmann::json::object()).value("name", "") == nodeName
                            && document.contains("spec") && document["spec"].is_object()) {
                            const auto& spec = document["spec"];
                            if (spec.contains("renewTime") && spec["renewTime"].is_string()
                                && spec.contains("leaseDurationSeconds") && spec["leaseDurationSeconds"].is_number_integer()) {
                                const auto renewed = parseRfc3339EpochMilliseconds(spec["renewTime"].get<std::string>());
                                const auto duration = spec["leaseDurationSeconds"].get<int64_t>();
                                const auto current = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch()).count();
                                if (renewed && duration > 0 && duration <= 3600 && *renewed <= current) {
                                    lease = {{"available", true}, {"healthy", current - *renewed <= duration * 1000},
                                             {"renew_time", spec["renewTime"]}, {"duration_seconds", duration}};
                                }
                            }
                        }
                    }
                }
                Models::CloudResponse response;
                response.success = true;
                response.message = "Kubernetes node resources retrieved.";
                response.data = {
                        {"node", nodeName},
                        {"observed_at_unix_ms", observedAtUnixMs},
                        {"ready", ready},
                        {"boot_id", node->status && node->status->node_info && node->status->node_info->boot_id
                                ? nlohmann::json(node->status->node_info->boot_id) : nlohmann::json(nullptr)},
                        {"lease", std::move(lease)},
                        {"capacity", resourceQuantityMap(node->status ? node->status->capacity : nullptr)},
                        {"allocatable", resourceQuantityMap(node->status ? node->status->allocatable : nullptr)},
                        {"metrics", std::move(metrics)},
                        {"scheduler_request_headroom", nullptr},
                        {"scheduler_request_headroom_proven", false},
                        {"scheduler_request_headroom_note", "This bounded observation does not sum scheduled Pod requests."}
                };
                sendJsonResponse(res, response);
            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Unable to retrieve Kubernetes node resources: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetRefinerStatus(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string namespaceName = req.has_param("namespace") ? trimCopy(req.get_param_value("namespace")) : "refiner";
                std::string deploymentName = req.has_param("deployment") ? trimCopy(req.get_param_value("deployment")) : "refiner";
                if (namespaceName.empty()) {
                    namespaceName = "refiner";
                }
                if (deploymentName.empty()) {
                    deploymentName = "refiner";
                }

                genericClient_t* deploymentClient = getGenericClient("apps", "v1", "deployments");
                if (!deploymentClient) {
                    return sendErrorResponse(res, 500, "Failed to create deployment client.");
                }
                auto deploymentJson = resolveRefinerDeployment(deploymentClient, namespaceName, deploymentName);
                genericClient_free(deploymentClient);
                if (!deploymentJson || !deploymentJson->is_object()) {
                    return sendErrorResponse(
                            res,
                            404,
                            "Refiner deployment '" + deploymentName + "' not found in namespace '" + namespaceName + "'."
                    );
                }

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "Refiner deployment status retrieved.";
                apiResponse.data = refinerDeploymentSummary(*deploymentJson, namespaceName, deploymentName);
                sendJsonResponse(res, apiResponse);
            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetWorkloadLogs(const httplib::Request& req, httplib::Response& res) {
            try {
                if (!req.has_param("namespace") || !req.has_param("deployment")) {
                    return sendErrorResponse(res, 400, "namespace and deployment are required.");
                }
                const std::string namespaceName = trimCopy(req.get_param_value("namespace"));
                const std::string deploymentName = trimCopy(req.get_param_value("deployment"));
                const auto isDnsLabel = [](const std::string& value) {
                    return !value.empty() && value.size() <= 63 && value.front() != '-' && value.back() != '-'
                            && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                                return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
                            });
                };
                if (!isDnsLabel(namespaceName) || !isDnsLabel(deploymentName)) {
                    return sendErrorResponse(res, 400, "namespace and deployment must be Kubernetes DNS labels.");
                }
                const std::string requestedContainer = req.has_param("container")
                        ? trimCopy(req.get_param_value("container"))
                        : std::string{};
                if (!requestedContainer.empty() && !isDnsLabel(requestedContainer)) {
                    return sendErrorResponse(res, 400, "container must be a Kubernetes DNS label.");
                }
                bool initContainer = false;
                if (req.has_param("init_container")) {
                    const std::string rawInitContainer = toLowerCopy(trimCopy(req.get_param_value("init_container")));
                    if (rawInitContainer != "true" && rawInitContainer != "false") {
                        return sendErrorResponse(res, 400, "init_container must be true or false.");
                    }
                    initContainer = rawInitContainer == "true";
                }
                if (initContainer && requestedContainer.empty()) {
                    return sendErrorResponse(res, 400, "init_container=true requires an explicit container name.");
                }

                const auto parseBoundedInt = [&req](const char* key, int fallback, int minimum, int maximum,
                                                     int& value) {
                    value = fallback;
                    if (!req.has_param(key)) return true;
                    const std::string raw = trimCopy(req.get_param_value(key));
                    if (raw.empty()) return false;
                    try {
                        size_t consumed = 0;
                        value = std::stoi(raw, &consumed);
                        return consumed == raw.size() && value >= minimum && value <= maximum;
                    } catch (const std::exception&) {
                        return false;
                    }
                };
                int sinceSeconds = 0;
                int tailLines = 0;
                if (!parseBoundedInt("since_seconds", 300, 1, 86400, sinceSeconds)
                    || !parseBoundedInt("tail_lines", 500, 1, 2000, tailLines)) {
                    return sendErrorResponse(res, 400, "since_seconds must be 1-86400 and tail_lines must be 1-2000.");
                }
                bool previous = false;
                if (req.has_param("previous")) {
                    const std::string rawPrevious = toLowerCopy(trimCopy(req.get_param_value("previous")));
                    if (rawPrevious != "true" && rawPrevious != "false") {
                        return sendErrorResponse(res, 400, "previous must be true or false.");
                    }
                    previous = rawPrevious == "true";
                }
                if (!workloadLogsApiClient) {
                    return sendErrorResponse(res, 503, "Kubernetes API client is unavailable.");
                }

                std::lock_guard<std::recursive_mutex> logsClientLock(workloadLogsClientMutex);
                const std::string appsGroup = "apps";
                const std::string apiVersion = "v1";
                const std::string deploymentsResource = "deployments";
                genericClient_t* deploymentClient = genericClient_create(
                        workloadLogsApiClient,
                        const_cast<char*>(appsGroup.c_str()),
                        const_cast<char*>(apiVersion.c_str()),
                        const_cast<char*>(deploymentsResource.c_str()));
                if (!deploymentClient) {
                    return sendErrorResponse(res, 503, "Kubernetes API client could not create a Deployment reader.");
                }
                char* deploymentRaw = Generic_readNamespacedResource(
                        deploymentClient,
                        const_cast<char*>(namespaceName.c_str()),
                        const_cast<char*>(deploymentName.c_str()));
                const int deploymentStatus = workloadLogsApiClient->response_code;
                genericClient_free(deploymentClient);
                if (!deploymentRaw || deploymentStatus < 200 || deploymentStatus >= 300) {
                    const int statusCode = deploymentStatus >= 400 && deploymentStatus <= 599 ? deploymentStatus : 502;
                    if (deploymentRaw) free(deploymentRaw);
                    return sendErrorResponse(res, statusCode, "Kubernetes API could not retrieve the requested Deployment.");
                }
                nlohmann::json deployment;
                try {
                    deployment = nlohmann::json::parse(deploymentRaw);
                } catch (const std::exception&) {
                    free(deploymentRaw);
                    return sendErrorResponse(res, 502, "Kubernetes API returned an invalid Deployment.");
                }
                free(deploymentRaw);
                if (!deployment.is_object()) {
                    return sendErrorResponse(res, 502, "Kubernetes API returned an invalid Deployment.");
                }
                const auto labelSelector = deploymentLabelSelector(deployment);
                if (!labelSelector) {
                    return sendErrorResponse(res, 422,
                            "Deployment requires a non-empty matchLabels selector; selector expressions are not supported.");
                }

                constexpr int maxPods = 20;
                constexpr int maxContainers = 40;
                constexpr size_t maxResponseLogBytes = 1024 * 1024;
                constexpr size_t maxSerializedResponseBytes = 8 * 1024 * 1024;
                constexpr int perContainerLogBytes = 128 * 1024;
                long podListStatus = 0;
                auto podListResult = listWorkloadPods(namespaceName, *labelSelector, maxPods, podListStatus);
                if (!podListResult) {
                    if (podListStatus >= 400 && podListStatus <= 599) {
                        return sendErrorResponse(res, static_cast<int>(podListStatus),
                                                 "Kubernetes API could not list matching pods.");
                    }
                    return sendErrorResponse(res, 502, "Kubernetes API returned an invalid pod list.");
                }
                nlohmann::json podList = std::move(*podListResult);

                nlohmann::json logItems = nlohmann::json::array();
                size_t totalLogBytes = 0;
                bool truncated = false;
                int podCount = 0;
                int containerCount = 0;
                int errorCount = 0;
                if (podList.contains("metadata") && podList["metadata"].is_object()) {
                    const auto continueIt = podList["metadata"].find("continue");
                    if (continueIt != podList["metadata"].end()
                        && continueIt->is_string()
                        && !continueIt->get<std::string>().empty()) {
                        truncated = true;
                    }
                }
                for (const auto& pod : podList["items"]) {
                    if (!pod.is_object()) continue;
                    if (podCount >= maxPods) {
                        truncated = true;
                        break;
                    }
                    const std::string podName = pod.value("metadata", nlohmann::json::object()).value("name", "");
                    if (!isDnsLabel(podName)) continue;
                    const std::string phase = pod.value("status", nlohmann::json::object()).value("phase", "Unknown");
                    const auto podSpec = pod.value("spec", nlohmann::json::object());
                    const auto containers = podSpec.value(
                            initContainer ? "initContainers" : "containers", nlohmann::json::array());
                    if (!containers.is_array()) continue;
                    ++podCount;
                    for (const auto& containerInfo : containers) {
                        if (!containerInfo.is_object()) continue;
                        if (containerCount >= maxContainers) {
                            truncated = true;
                            break;
                        }
                        const std::string containerName = containerInfo.value("name", "");
                        if (!isDnsLabel(containerName)) continue;
                        if (!requestedContainer.empty() && containerName != requestedContainer) continue;
                        ++containerCount;
                        const size_t remainingBytes = maxResponseLogBytes - totalLogBytes;
                        if (remainingBytes == 0) {
                            truncated = true;
                            break;
                        }
                        int limitBytes = static_cast<int>(std::min(remainingBytes, static_cast<size_t>(perContainerLogBytes)));
                        nlohmann::json logItem = {
                                {"pod", podName}, {"container", containerName}, {"phase", phase},
                                {"container_type", initContainer ? "init" : "application"},
                                {"previous", previous}, {"truncated", false}
                        };
                        bool logTruncated = false;
                        auto rawLog = readBoundedWorkloadLog(
                                workloadLogsApiClient,
                                podName,
                                namespaceName,
                                containerName,
                                sinceSeconds,
                                tailLines,
                                limitBytes,
                                previous,
                                logTruncated);
                        const int logStatus = workloadLogsApiClient->response_code;
                        if (rawLog && logStatus >= 200 && logStatus < 300) {
                            std::string content = std::move(*rawLog);
                            const size_t allowedBytes = std::min(remainingBytes, static_cast<size_t>(perContainerLogBytes));
                            if (content.size() > allowedBytes) {
                                content.resize(allowedBytes);
                                logTruncated = true;
                            }
                            totalLogBytes += content.size();
                            logItem["logs"] = std::move(content);
                            if (logTruncated) {
                                logItem["truncated"] = true;
                                truncated = true;
                            }
                        } else {
                            ++errorCount;
                            logItem["error"] = "Kubernetes API could not retrieve this container log.";
                            logItem["status_code"] = logStatus;
                        }
                        logItems.push_back(std::move(logItem));
                        if (totalLogBytes >= maxResponseLogBytes) {
                            truncated = true;
                            break;
                        }
                    }
                    if (truncated && (totalLogBytes >= maxResponseLogBytes || containerCount >= maxContainers)) break;
                }
                if (!requestedContainer.empty() && podCount > 0 && containerCount == 0) {
                    return sendErrorResponse(res, 404, "Requested container is not present in matching Deployment Pods.");
                }

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = logItems.empty() ? "No pods matched the Deployment selector." : "Bounded workload logs retrieved.";
                apiResponse.data = {
                        {"namespace", namespaceName},
                        {"deployment", deploymentName},
                        {"container", requestedContainer},
                        {"init_container", initContainer},
                        {"since_seconds", sinceSeconds},
                        {"tail_lines", tailLines},
                        {"previous", previous},
                        {"pods_considered", podCount},
                        {"containers_considered", containerCount},
                        {"error_count", errorCount},
                        {"truncated", truncated},
                        {"items", std::move(logItems)}
                };
                while (apiResponse.toJsonString().dump(4).size() > maxSerializedResponseBytes) {
                    bool removedLogContent = false;
                    for (auto item = apiResponse.data["items"].rbegin();
                         item != apiResponse.data["items"].rend();
                         ++item) {
                        if (item->is_object() && item->contains("logs") && item->at("logs").is_string()
                            && !item->at("logs").get_ref<const std::string&>().empty()) {
                            (*item)["logs"] = "";
                            (*item)["truncated"] = true;
                            removedLogContent = true;
                            break;
                        }
                    }
                    if (!removedLogContent) {
                        return sendErrorResponse(res, 502, "Bounded Kubernetes log response exceeded its size limit.");
                    }
                    apiResponse.data["truncated"] = true;
                }
                sendJsonResponse(res, apiResponse);
            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Unable to retrieve bounded workload logs: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleScaleRefiner(
                const httplib::Request& req,
                httplib::Response& res,
                const std::function<void(const nlohmann::json&)>& onAccepted
        ) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                auto jsonBody = nlohmann::json::parse(req.body);
                if (!jsonBody.is_object()) {
                    return sendErrorResponse(res, 400, "Invalid JSON body. Expected an object.");
                }

                // A missing or blank name means the configured one. Any other
                // name is refused before the Kubernetes API is asked.
                const std::string requestedNamespace = trimCopy(jsonBody.value("namespace", refinerNamespace));
                const std::string requestedDeployment = trimCopy(jsonBody.value("deployment", refinerDeployment));
                if ((!requestedNamespace.empty() && requestedNamespace != refinerNamespace)
                        || (!requestedDeployment.empty() && requestedDeployment != refinerDeployment)) {
                    return sendErrorResponse(
                            res,
                            403,
                            "This route scales only deployment '" + refinerDeployment
                                    + "' in namespace '" + refinerNamespace + "'."
                    );
                }

                std::int64_t replicas = -1;
                if (jsonBody.contains("replicas")) {
                    const auto& replicasNode = jsonBody["replicas"];
                    if (replicasNode.is_number_integer()) {
                        replicas = replicasNode.get<std::int64_t>();
                    } else if (replicasNode.is_string()) {
                        try {
                            replicas = std::stoi(trimCopy(replicasNode.get<std::string>()));
                        } catch (const std::exception&) {
                            replicas = -1;
                        }
                    }
                }
                if (replicas < 0) {
                    return sendErrorResponse(res, 400, "replicas must be a whole number of at least 0.");
                }
                if (replicas > refinerMaxReplicas) {
                    return sendErrorResponse(
                            res,
                            400,
                            "The limit for Refiner replicas is " + std::to_string(refinerMaxReplicas)
                                    + " (NMC_REFINER_MAX_REPLICAS); Refiner's jobs and file stores"
                                      " expect a single process."
                    );
                }

                genericClient_t* deploymentClient = getGenericClient("apps", "v1", "deployments");
                if (!deploymentClient) {
                    return sendErrorResponse(res, 500, "Failed to create deployment client.");
                }

                // The status route shares this lookup, which may answer with a
                // Deployment of another name. Only the configured one is changed.
                clearLastAnswer(apiClient);
                const auto deploymentJson =
                        resolveRefinerDeployment(deploymentClient, refinerNamespace, refinerDeployment);
                if (!deploymentJson || !isDeploymentNamed(*deploymentJson, refinerNamespace, refinerDeployment)) {
                    genericClient_free(deploymentClient);
                    return sendErrorResponse(
                            res,
                            404,
                            "Refiner deployment '" + refinerDeployment + "' not found in namespace '"
                                    + refinerNamespace + "'."
                    );
                }

                nlohmann::json patchBody = {
                        {"spec", {{"replicas", replicas}}}
                };
                clearLastAnswer(apiClient);
                const std::unique_ptr<char, decltype(&free)> patchedRaw(
                        mergePatchNamespacedResource(
                                deploymentClient,
                                refinerNamespace.c_str(),
                                refinerDeployment.c_str(),
                                patchBody.dump().c_str()
                        ),
                        &free
                );
                const int patchStatus = apiClient->response_code;
                clearLastAnswer(apiClient);
                genericClient_free(deploymentClient);

                // The client also returns a body when Kubernetes refuses the
                // change, so only the status tells whether it was accepted.
                if (patchStatus == 0) {
                    return sendErrorResponse(
                            res,
                            502,
                            "Kubernetes gave no answer, so it is unknown whether the Refiner deployment was scaled."
                    );
                }
                if (patchStatus < 200 || patchStatus >= 300) {
                    const std::string reason = kubernetesRefusalReason(patchedRaw.get());
                    // A 401 concerns this server's own access to Kubernetes, not the caller's.
                    return sendErrorResponse(
                            res,
                            patchStatus >= 400 && patchStatus != 401 ? patchStatus : 502,
                            "Kubernetes refused the change with status " + std::to_string(patchStatus)
                                    + (reason.empty() ? "" : " (" + reason + ")")
                                    + "; the Refiner deployment was not scaled."
                    );
                }

                const auto patchedJson =
                        nlohmann::json::parse(patchedRaw ? patchedRaw.get() : "", nullptr, false);
                const auto acceptedReplicas = isDeploymentNamed(patchedJson, refinerNamespace, refinerDeployment)
                        ? wantedReplicas(patchedJson)
                        : std::nullopt;
                if (!acceptedReplicas) {
                    return sendErrorResponse(
                            res,
                            502,
                            "Kubernetes answered with status " + std::to_string(patchStatus)
                                    + " but returned no Deployment; check how many Refiner replicas are set."
                    );
                }

                if (onAccepted) {
                    const auto replicasBefore = wantedReplicas(*deploymentJson);
                    onAccepted({
                            {"namespace", refinerNamespace},
                            {"deployment", refinerDeployment},
                            {"replicas_before", replicasBefore ? nlohmann::json(*replicasBefore) : nlohmann::json()},
                            {"replicas_after", *acceptedReplicas}
                    });
                }

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "Refiner deployment scaled successfully.";
                apiResponse.data = refinerDeploymentSummary(patchedJson, refinerNamespace, refinerDeployment);
                sendJsonResponse(res, apiResponse);
            } catch (const nlohmann::json::parse_error& e) {
                sendErrorResponse(res, 400, "Invalid JSON body: " + std::string(e.what()));
            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleResumeK8sCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing cluster ID.");
                }

                genericClient_t *genericClient = getGenericClient(K8S_CLUSTER_CRD_GROUP, K8S_CLUSTER_CRD_VERSION, K8S_CLUSTER_CRD_PLURAL);
                if (!genericClient) {
                    return sendErrorResponse(res, 500, "Failed to create generic Kubernetes client.");
                }

                // Patch the CRD to change its state to "Running"
                nlohmann::json patch_body = {
                        {"spec", {{"state", "Running"}}}
                };

                // FIX: The signature for Generic_patchNamespacedResource has changed.
                // The content type is no longer a simple char*. Passing NULL to satisfy the compiler.
                // NOTE: For this to work at runtime, the API server must know the patch type.
                // The correct method with this library version is likely to set the 'Content-Type'
                // header in the 'headerParameters' argument, which is more complex.
                char *patched_object_str = Generic_patchNamespacedResource(
                        genericClient,
                        (char*)"default", // Assuming namespace 'default'
                        (char*)id.c_str(),
                        (char*)patch_body.dump().c_str(),
                        NULL, // queryParameters
                        NULL, // headerParameters
                        NULL, // formParameters
                        NULL, // cType -> This argument now expects a list_t*, not char*
                        NULL  // contentType
                );

                if (patched_object_str) {
                    auto patched_obj = nlohmann::json::parse(patched_object_str);
                    if (auto updatedCluster = parseKubernetesObjectToK8sCluster(patched_obj)) {
                        bool snapshotChanged = false;
                        const int64_t mutationTs = static_cast<int64_t>(std::time(nullptr)) * 1000;
                        {
                            std::lock_guard<std::mutex> lock(dataMutex);
                            snapshotChanged = upsertClusterRecord(k8sClustersRef, *updatedCluster);
                        }
                        Models::CloudResponse apiResponse;
                        apiResponse.success = true;
                        apiResponse.message = "K8s cluster '" + id + "' resumed successfully.";
                        apiResponse.data = updatedCluster->toJsonString();
                        sendJsonResponse(res, apiResponse);
                        if (snapshotChanged && scheduleStateSnapshot) {
                            scheduleStateSnapshot(mutationTs);
                        }
                    } else {
                        sendErrorResponse(res, 500, "Failed to parse patched Kubernetes object for cluster '" + id + "'.");
                    }
                } else if (apiClient->response_code == 404) {
                    sendErrorResponse(res, 404, "K8s cluster '" + id + "' not found.");
                } else {
                    std::string error_message = "Failed to resume K8s cluster '" + id + "'.";
                    if (apiClient->response_code >= 400) {
                        error_message += " Error code: " + std::to_string(apiClient->response_code);
                    }
                    sendErrorResponse(res, apiClient->response_code, error_message);
                }
                if (patched_object_str) free(patched_object_str);
                genericClient_free(genericClient);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleSuspendK8sCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing cluster ID.");
                }

                genericClient_t *genericClient = getGenericClient(K8S_CLUSTER_CRD_GROUP, K8S_CLUSTER_CRD_VERSION, K8S_CLUSTER_CRD_PLURAL);
                if (!genericClient) {
                    return sendErrorResponse(res, 500, "Failed to create generic Kubernetes client.");
                }

                // Patch the CRD to change its state to "Suspended"
                nlohmann::json patch_body = {
                        {"spec", {{"state", "Suspended"}}}
                };

                // FIX: The signature for Generic_patchNamespacedResource has changed.
                // The content type is no longer a simple char*. Passing NULL to satisfy the compiler.
                // See note in handleResumeK8sCluster.
                char *patched_object_str = Generic_patchNamespacedResource(
                        genericClient,
                        (char*)"default", // Assuming namespace 'default'
                        (char*)id.c_str(),
                        (char*)patch_body.dump().c_str(),
                        NULL, // queryParameters
                        NULL, // headerParameters
                        NULL, // formParameters
                        NULL, // cType -> This argument now expects a list_t*, not char*
                        NULL  // contentType
                );

                if (patched_object_str) {
                    auto patched_obj = nlohmann::json::parse(patched_object_str);
                    if (auto updatedCluster = parseKubernetesObjectToK8sCluster(patched_obj)) {
                        bool snapshotChanged = false;
                        const int64_t mutationTs = static_cast<int64_t>(std::time(nullptr)) * 1000;
                        {
                            std::lock_guard<std::mutex> lock(dataMutex);
                            snapshotChanged = upsertClusterRecord(k8sClustersRef, *updatedCluster);
                        }
                        Models::CloudResponse apiResponse;
                        apiResponse.success = true;
                        apiResponse.message = "K8s cluster '" + id + "' suspended successfully.";
                        apiResponse.data = updatedCluster->toJsonString();
                        sendJsonResponse(res, apiResponse);
                        if (snapshotChanged && scheduleStateSnapshot) {
                            scheduleStateSnapshot(mutationTs);
                        }
                    } else {
                        sendErrorResponse(res, 500, "Failed to parse patched Kubernetes object for cluster '" + id + "'.");
                    }
                } else if (apiClient->response_code == 404) {
                    sendErrorResponse(res, 404, "K8s cluster '" + id + "' not found.");
                } else {
                    std::string error_message = "Failed to suspend K8s cluster '" + id + "'.";
                    if (apiClient->response_code >= 400) {
                        error_message += " Error code: " + std::to_string(apiClient->response_code);
                    }
                    sendErrorResponse(res, apiClient->response_code, error_message);
                }
                if (patched_object_str) free(patched_object_str);
                genericClient_free(genericClient);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        // Vcluster management implementation
        void K8sHandlers::handleListVClusters(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                const std::string filterName = req.get_param_value("filter-name");

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.data = nlohmann::json::object();
                apiResponse.data["vclusters"] = nlohmann::json::array();

                // List all namespaces and find vcluster StatefulSets
                genericClient_t *namespaceClient = getGenericClient("", "v1", "namespaces");
                if (!namespaceClient) {
                    return sendErrorResponse(res, 500, "Failed to create namespace client.");
                }

                char *ns_list_str = Generic_list(namespaceClient);
                if (!ns_list_str) {
                    genericClient_free(namespaceClient);
                    return sendErrorResponse(res, 500, "Failed to list namespaces.");
                }

                auto ns_list = nlohmann::json::parse(ns_list_str);
                free(ns_list_str);
                genericClient_free(namespaceClient);

                genericClient_t *stsClient = getGenericClient("apps", "v1", "statefulsets");
                if (!stsClient) {
                    return sendErrorResponse(res, 500, "Failed to create StatefulSet client.");
                }

                if (ns_list.contains("items") && ns_list["items"].is_array()) {
                    for (const auto& ns : ns_list["items"]) {
                        std::string ns_name = ns["metadata"].value("name", "");
                        if (ns_name.find("vcluster") == std::string::npos) {
                            continue;
                        }

                        char *sts_list_str = Generic_listNamespaced(stsClient, (char*)ns_name.c_str());
                        if (!sts_list_str) continue;

                        auto sts_list = nlohmann::json::parse(sts_list_str);
                        free(sts_list_str);

                        if (sts_list.contains("items") && sts_list["items"].is_array()) {
                            for (const auto& sts : sts_list["items"]) {
                                auto labels = sts["metadata"].value("labels", nlohmann::json::object());
                                if (labels.value("vcluster.loft.sh/managed-by", "") == "nmc-server") {
                                    Models::K8sCluster vcluster;
                                    vcluster.id = sts["metadata"].value("uid", "");
                                    vcluster.name = sts["metadata"].value("name", "");
                                    vcluster.region = "vcluster";
                                    vcluster.is_vcluster = true;
                                    vcluster.parent_cluster = basePath ? std::string(basePath) : "local";
                                    vcluster.vcluster_namespace = ns_name;

                                    // Determine status from StatefulSet
                                    int readyReplicas = sts["status"].value("readyReplicas", 0);
                                    int replicas = sts["spec"].value("replicas", 1);
                                    if (readyReplicas >= replicas) {
                                        vcluster.status = "Running";
                                    } else if (readyReplicas > 0) {
                                        vcluster.status = "Degraded";
                                    } else {
                                        vcluster.status = "Pending";
                                    }

                                    nlohmann::json vclusterJson = vcluster.toJsonString();
                                    if (clusterMatchesFilter(vclusterJson, filterName)) {
                                        apiResponse.data["vclusters"].push_back(vclusterJson);
                                    }
                                }
                            }
                        }
                    }
                }

                genericClient_free(stsClient);

                apiResponse.message = apiResponse.data["vclusters"].empty()
                                      ? "No vclusters found."
                                      : "Successfully listed vclusters.";
                sendJsonResponse(res, apiResponse);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetVCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing vcluster identifier.");
                }

                // Search for vcluster in all namespaces
                genericClient_t *namespaceClient = getGenericClient("", "v1", "namespaces");
                if (!namespaceClient) {
                    return sendErrorResponse(res, 500, "Failed to create namespace client.");
                }

                char *ns_list_str = Generic_list(namespaceClient);
                if (!ns_list_str) {
                    genericClient_free(namespaceClient);
                    return sendErrorResponse(res, 500, "Failed to list namespaces.");
                }

                auto ns_list = nlohmann::json::parse(ns_list_str);
                free(ns_list_str);
                genericClient_free(namespaceClient);

                genericClient_t *stsClient = getGenericClient("apps", "v1", "statefulsets");
                if (!stsClient) {
                    return sendErrorResponse(res, 500, "Failed to create StatefulSet client.");
                }

                bool found = false;
                Models::K8sCluster vcluster;

                if (ns_list.contains("items") && ns_list["items"].is_array()) {
                    for (const auto& ns : ns_list["items"]) {
                        std::string ns_name = ns["metadata"].value("name", "");
                        if (ns_name.find("vcluster") == std::string::npos) {
                            continue;
                        }

                        char *sts_read_str = Generic_readNamespacedResource(
                            stsClient,
                            (char*)ns_name.c_str(),
                            (char*)id.c_str()
                        );

                        if (sts_read_str) {
                            auto sts = nlohmann::json::parse(sts_read_str);
                            free(sts_read_str);

                            auto labels = sts["metadata"].value("labels", nlohmann::json::object());
                            if (labels.value("vcluster.loft.sh/managed-by", "") == "nmc-server") {
                                vcluster.id = sts["metadata"].value("uid", "");
                                vcluster.name = sts["metadata"].value("name", "");
                                vcluster.region = "vcluster";
                                vcluster.is_vcluster = true;
                                vcluster.parent_cluster = basePath ? std::string(basePath) : "local";
                                vcluster.vcluster_namespace = ns_name;

                                int readyReplicas = sts["status"].value("readyReplicas", 0);
                                int replicas = sts["spec"].value("replicas", 1);
                                if (readyReplicas >= replicas) {
                                    vcluster.status = "Running";
                                } else if (readyReplicas > 0) {
                                    vcluster.status = "Degraded";
                                } else {
                                    vcluster.status = "Pending";
                                }

                                found = true;
                                break;
                            }
                        }
                    }
                }

                genericClient_free(stsClient);

                if (!found) {
                    return sendErrorResponse(res, 404, "VCluster '" + id + "' not found.");
                }

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "VCluster '" + id + "' retrieved successfully.";
                apiResponse.data = vcluster.toJsonString();
                sendJsonResponse(res, apiResponse);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleDeleteVCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing vcluster identifier.");
                }

                // Find and delete the vcluster StatefulSet and its namespace
                genericClient_t *namespaceClient = getGenericClient("", "v1", "namespaces");
                if (!namespaceClient) {
                    return sendErrorResponse(res, 500, "Failed to create namespace client.");
                }

                char *ns_list_str = Generic_list(namespaceClient);
                if (!ns_list_str) {
                    genericClient_free(namespaceClient);
                    return sendErrorResponse(res, 500, "Failed to list namespaces.");
                }

                auto ns_list = nlohmann::json::parse(ns_list_str);
                free(ns_list_str);

                genericClient_t *stsClient = getGenericClient("apps", "v1", "statefulsets");
                if (!stsClient) {
                    genericClient_free(namespaceClient);
                    return sendErrorResponse(res, 500, "Failed to create StatefulSet client.");
                }

                bool found = false;
                std::string target_namespace;

                if (ns_list.contains("items") && ns_list["items"].is_array()) {
                    for (const auto& ns : ns_list["items"]) {
                        std::string ns_name = ns["metadata"].value("name", "");
                        if (ns_name.find("vcluster") == std::string::npos) {
                            continue;
                        }

                        char *sts_read_str = Generic_readNamespacedResource(
                            stsClient,
                            (char*)ns_name.c_str(),
                            (char*)id.c_str()
                        );

                        if (sts_read_str) {
                            auto sts = nlohmann::json::parse(sts_read_str);
                            free(sts_read_str);

                            auto labels = sts["metadata"].value("labels", nlohmann::json::object());
                            if (labels.value("vcluster.loft.sh/managed-by", "") == "nmc-server") {
                                target_namespace = ns_name;
                                found = true;
                                break;
                            }
                        }
                    }
                }

                if (!found) {
                    genericClient_free(stsClient);
                    genericClient_free(namespaceClient);
                    return sendErrorResponse(res, 404, "VCluster '" + id + "' not found.");
                }

                // Delete the StatefulSet
                char *sts_delete_str = Generic_deleteNamespacedResource(
                    stsClient,
                    (char*)target_namespace.c_str(),
                    (char*)id.c_str()
                );
                if (sts_delete_str) free(sts_delete_str);
                genericClient_free(stsClient);

                // Optionally delete the namespace
                char *ns_delete_str = Generic_deleteResource(
                    namespaceClient,
                    (char*)target_namespace.c_str()
                );
                if (ns_delete_str) free(ns_delete_str);
                genericClient_free(namespaceClient);

                bool removedConfig = false;
                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    auto directIt = vclusterConfigsRef.find(id);
                    if (directIt != vclusterConfigsRef.end()) {
                        vclusterConfigsRef.erase(directIt);
                        removedConfig = true;
                    } else {
                        for (auto it = vclusterConfigsRef.begin(); it != vclusterConfigsRef.end(); ++it) {
                            if (it->second.vcluster_name == id) {
                                vclusterConfigsRef.erase(it);
                                removedConfig = true;
                                break;
                            }
                        }
                    }
                }
                if (removedConfig && scheduleStateSnapshot) {
                    scheduleStateSnapshot(static_cast<int64_t>(std::time(nullptr)) * 1000);
                }

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "VCluster '" + id + "' deleted successfully.";
                sendJsonResponse(res, apiResponse);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        void K8sHandlers::handleGetVClusterKubeConfig(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                std::string id = extractClusterIdentifierFromRequest(req);
                if (id.empty()) {
                    return sendErrorResponse(res, 400, "Missing vcluster identifier.");
                }

                LocatedVCluster located;
                std::string locateError;
                const int locateStatus = locateVCluster(id, located, locateError);
                if (locateStatus != 200) {
                    return sendErrorResponse(res, locateStatus, locateError);
                }

                // Get the kubeconfig from the vcluster secret
                const std::string secret_name = "vc-" + id;
                const auto secret = callGeneric("", "v1", "secrets", [&](genericClient_t* client) {
                    return Generic_readNamespacedResource(client, located.namespaceName.c_str(), secret_name.c_str());
                });
                if (secret.status == 404) {
                    return sendErrorResponse(res, 404, "VCluster kubeconfig secret not found.");
                }
                if (!secret.ok() || !secret.hasJsonBody) {
                    return sendErrorResponse(res, 502, "Failed to read the vcluster kubeconfig secret (Kubernetes HTTP " +
                                                       std::to_string(secret.status) + ").");
                }

                // Secret data is base64-encoded; the old handler returned it
                // still encoded (NMC-G07).
                if (!secret.body.contains("data") || !secret.body["data"].is_object() ||
                    !secret.body["data"].contains("config") || !secret.body["data"]["config"].is_string()) {
                    return sendErrorResponse(res, 404, "Kubeconfig for vcluster '" + id + "' is not yet available.");
                }
                std::string kubeconfig_content;
                if (!decodeBase64(secret.body["data"]["config"].get<std::string>(), kubeconfig_content)) {
                    return sendErrorResponse(res, 502, "The vcluster kubeconfig secret is not valid base64.");
                }

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "VCluster kubeconfig retrieved successfully.";
                apiResponse.data["kubeconfig"] = kubeconfig_content;
                res.set_header("Cache-Control", "no-store");
                sendJsonResponse(res, apiResponse);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

    } // namespace Server
} // namespace NMC
