// K8sHandlers_VCluster_Advanced.cpp
// Advanced VCluster implementation with full feature support
// This file contains the enhanced implementations to be integrated into K8sHandlers.cpp

#include "K8sHandlers.h"
#include "../Models/VClusterConfig.h"
#include "Utils.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <sstream>

namespace NMC {
    namespace Server {

        namespace {
            /// Image repositories a vcluster may run (NMC_VCLUSTER_ALLOWED_IMAGES,
            /// comma separated). An entry ending in '/' allows every repository
            /// under that prefix; any other entry must match exactly. The
            /// default is the upstream vcluster image only (NMC-G06).
            bool vclusterImageAllowed(const std::string& repository, const std::string& tag) {
                if (repository.empty() || tag.empty() || tag.size() > 128) {
                    return false;
                }
                for (const char ch : tag) {
                    if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '_' || ch == '-')) {
                        return false;
                    }
                }
                for (const char ch : repository) {
                    if (!(std::islower(static_cast<unsigned char>(ch)) || std::isdigit(static_cast<unsigned char>(ch)) ||
                          ch == '.' || ch == '_' || ch == '-' || ch == '/' || ch == ':')) {
                        return false;
                    }
                }
                const char* configured = std::getenv("NMC_VCLUSTER_ALLOWED_IMAGES");
                const std::string list = (configured != nullptr && *configured != '\0')
                                         ? std::string(configured)
                                         : std::string("ghcr.io/loft-sh/vcluster");
                std::stringstream entries(list);
                std::string entry;
                while (std::getline(entries, entry, ',')) {
                    const auto first = entry.find_first_not_of(" \t");
                    const auto last = entry.find_last_not_of(" \t");
                    if (first == std::string::npos) {
                        continue;
                    }
                    entry = entry.substr(first, last - first + 1);
                    if (!entry.empty() && entry.back() == '/') {
                        if (repository.rfind(entry, 0) == 0 && repository.size() > entry.size()) {
                            return true;
                        }
                    } else if (repository == entry) {
                        return true;
                    }
                }
                return false;
            }

            bool isNmcManaged(const nlohmann::json& object) {
                if (!object.is_object() || !object.contains("metadata") || !object["metadata"].is_object()) {
                    return false;
                }
                const auto& metadata = object["metadata"];
                if (!metadata.contains("labels") || !metadata["labels"].is_object()) {
                    return false;
                }
                const auto& labels = metadata["labels"];
                return labels.contains("vcluster.loft.sh/managed-by") &&
                       labels["vcluster.loft.sh/managed-by"].is_string() &&
                       labels["vcluster.loft.sh/managed-by"].get<std::string>() == "nmc-server";
            }
        } // namespace

        // ============================================================================
        // HELPER METHODS
        // ============================================================================

        bool K8sHandlers::isDnsLabel(const std::string& value) {
            if (value.empty() || value.size() > 63) {
                return false;
            }
            for (size_t i = 0; i < value.size(); ++i) {
                const char ch = value[i];
                const bool alnum = std::islower(static_cast<unsigned char>(ch)) || std::isdigit(static_cast<unsigned char>(ch));
                if (!alnum && !(ch == '-' && i > 0 && i + 1 < value.size())) {
                    return false;
                }
            }
            return true;
        }

        bool K8sHandlers::K8sCallResult::returned(const std::string& kind, const std::string& name) const {
            return ok() && body.is_object() && body.value("kind", nlohmann::json()) == kind
                && body.contains("metadata") && body["metadata"].is_object()
                && body["metadata"].value("name", nlohmann::json()) == name;
        }

        std::string K8sHandlers::K8sCallResult::failure(const std::string& subject, const std::string& participle) const {
            if (status < 300) {
                return "It is not known whether " + subject + " was " + participle + ": Kubernetes "
                    + (ok() ? "answered with status " + std::to_string(status) + " but not with the expected object."
                            : std::string("gave no answer."));
            }
            std::string reason;
            if (body.is_object() && body.contains("reason") && body["reason"].is_string()) {
                reason = body["reason"].get<std::string>();
            }
            const bool oneWord = !reason.empty() && reason.size() <= 64
                && std::all_of(reason.begin(), reason.end(), [](unsigned char ch) { return std::isalpha(ch) != 0; });
            return subject + " was not " + participle + ": Kubernetes refused it with status " + std::to_string(status)
                + (oneWord ? " (" + reason + ")." : ".");
        }

        int K8sHandlers::K8sCallResult::errorStatus() const {
            return status >= 400 && status != 401 ? static_cast<int>(status) : 502;
        }

        void K8sHandlers::clearLastAnswer() {
            if (!apiClient) {
                return;
            }
            std::free(apiClient->dataReceived);
            apiClient->dataReceived = nullptr;
            apiClient->dataReceivedLen = 0;
            apiClient->response_code = 0;
        }

        K8sHandlers::K8sCallResult K8sHandlers::callGeneric(const std::string& group,
                                                            const std::string& version,
                                                            const std::string& plural,
                                                            const std::function<char*(genericClient_t*)>& call) {
            K8sCallResult result;
            std::unique_ptr<genericClient_t, void (*)(genericClient_t*)> client(
                    getGenericClient(group, version, plural), &genericClient_free);
            if (!client) {
                return result;
            }
            clearLastAnswer();
            std::unique_ptr<char, void (*)(void*)> raw(call(client.get()), &std::free);
            result.status = apiClient ? apiClient->response_code : 0;
            if (raw && *raw.get() != '\0') {
                auto parsed = nlohmann::json::parse(raw.get(), nullptr, false);
                if (!parsed.is_discarded()) {
                    result.body = std::move(parsed);
                    result.hasJsonBody = true;
                }
            }
            return result;
        }

        int K8sHandlers::locateVCluster(const std::string& id, LocatedVCluster& out, std::string& error) {
            out = LocatedVCluster{};
            if (!isDnsLabel(id)) {
                error = "Invalid vcluster identifier: expected a DNS-1123 label.";
                return 400;
            }
            const auto namespaces = callGeneric("", "v1", "namespaces", [](genericClient_t* client) {
                return Generic_list(client);
            });
            if (!namespaces.ok() || !namespaces.hasJsonBody) {
                error = "Failed to list namespaces (Kubernetes HTTP " + std::to_string(namespaces.status) + ").";
                return 502;
            }
            if (!namespaces.body.contains("items") || !namespaces.body["items"].is_array()) {
                error = "VCluster '" + id + "' not found.";
                return 404;
            }
            for (const auto& ns : namespaces.body["items"]) {
                if (!isNmcManaged(ns)) {
                    continue;
                }
                const std::string nsName = ns["metadata"].value("name", "");
                if (!isDnsLabel(nsName)) {
                    continue;
                }
                const auto sts = callGeneric("apps", "v1", "statefulsets", [&](genericClient_t* client) {
                    return Generic_readNamespacedResource(client, const_cast<char*>(nsName.c_str()), const_cast<char*>(id.c_str()));
                });
                if (sts.status == 404) {
                    continue;
                }
                if (!sts.ok() || !sts.hasJsonBody) {
                    error = "Failed to read StatefulSet " + nsName + "/" + id + " (Kubernetes HTTP " +
                            std::to_string(sts.status) + ").";
                    return 502;
                }
                if (isNmcManaged(sts.body)) {
                    out.namespaceName = nsName;
                    out.statefulSet = sts.body;
                    return 200;
                }
            }
            error = "VCluster '" + id + "' not found.";
            return 404;
        }

        bool K8sHandlers::createServiceAccount(const std::string& ns, const std::string& name) {
            nlohmann::json saObj = {
                {"apiVersion", "v1"},
                {"kind", "ServiceAccount"},
                {"metadata", {
                    {"name", name},
                    {"namespace", ns},
                    {"labels", {
                        {"app.kubernetes.io/managed-by", "nmc-server"},
                        {"app.kubernetes.io/component", "vcluster"}
                    }}
                }}
            };

            const std::string body = saObj.dump();
            const auto result = callGeneric("", "v1", "serviceaccounts", [&](genericClient_t* client) {
                return Generic_createNamespacedResource(client, const_cast<char*>(ns.c_str()), const_cast<char*>(body.c_str()));
            });
            return result.ok() || result.status == 409; // 409: already exists in our own namespace
        }

        bool K8sHandlers::createRBACResources(const std::string& ns, const std::string& sa_name,
                                               const std::vector<std::string>& roles) {
            (void)roles; // caller-supplied role lists are not honoured: the Role below is fixed
            // The vcluster syncer needs to manage workload objects inside its
            // own host namespace only. Earlier code granted '*' verbs on '*'
            // resources in the core, apps and rbac groups, which let anything
            // running as this ServiceAccount read every Secret and bind any
            // role in the namespace (NMC-G06). The rules below follow the
            // upstream vcluster chart's namespaced Role, with no RBAC group.
            const nlohmann::json readWrite = nlohmann::json::array({"get", "list", "watch", "create", "update", "patch", "delete"});
            const nlohmann::json readOnly = nlohmann::json::array({"get", "list", "watch"});
            nlohmann::json roleObj = {
                {"apiVersion", "rbac.authorization.k8s.io/v1"},
                {"kind", "Role"},
                {"metadata", {
                    {"name", sa_name + "-role"},
                    {"namespace", ns},
                    {"labels", {{"app.kubernetes.io/managed-by", "nmc-server"}}}
                }},
                {"rules", nlohmann::json::array({
                    {
                        {"apiGroups", nlohmann::json::array({""})},
                        {"resources", nlohmann::json::array({"pods", "pods/log", "pods/status", "pods/attach",
                                                             "pods/portforward", "pods/exec", "services",
                                                             "endpoints", "configmaps", "secrets",
                                                             "persistentvolumeclaims", "serviceaccounts", "events"})},
                        {"verbs", readWrite}
                    },
                    {
                        {"apiGroups", nlohmann::json::array({"apps"})},
                        {"resources", nlohmann::json::array({"statefulsets", "replicasets", "deployments"})},
                        {"verbs", readOnly}
                    },
                    {
                        {"apiGroups", nlohmann::json::array({"discovery.k8s.io"})},
                        {"resources", nlohmann::json::array({"endpointslices"})},
                        {"verbs", readWrite}
                    },
                    {
                        {"apiGroups", nlohmann::json::array({"networking.k8s.io"})},
                        {"resources", nlohmann::json::array({"ingresses"})},
                        {"verbs", readWrite}
                    }
                })}
            };

            const std::string roleBody = roleObj.dump();
            const auto role = callGeneric("rbac.authorization.k8s.io", "v1", "roles", [&](genericClient_t* client) {
                return Generic_createNamespacedResource(client, const_cast<char*>(ns.c_str()), const_cast<char*>(roleBody.c_str()));
            });
            if (role.status == 409) {
                // An older Continuum created this Role with wildcard rules;
                // replace it so the narrowed rules take effect.
                const std::string roleName = sa_name + "-role";
                const auto replaced = callGeneric("rbac.authorization.k8s.io", "v1", "roles", [&](genericClient_t* client) {
                    return Generic_replaceNamespacedResource(client, ns.c_str(), roleName.c_str(), roleBody.c_str());
                });
                if (!replaced.ok()) {
                    return false;
                }
            } else if (!role.ok()) {
                return false;
            }

            nlohmann::json rbObj = {
                {"apiVersion", "rbac.authorization.k8s.io/v1"},
                {"kind", "RoleBinding"},
                {"metadata", {
                    {"name", sa_name + "-rolebinding"},
                    {"namespace", ns},
                    {"labels", {{"app.kubernetes.io/managed-by", "nmc-server"}}}
                }},
                {"roleRef", {
                    {"apiGroup", "rbac.authorization.k8s.io"},
                    {"kind", "Role"},
                    {"name", sa_name + "-role"}
                }},
                {"subjects", nlohmann::json::array({
                    {
                        {"kind", "ServiceAccount"},
                        {"name", sa_name},
                        {"namespace", ns}
                    }
                })}
            };

            const std::string bindingBody = rbObj.dump();
            const auto binding = callGeneric("rbac.authorization.k8s.io", "v1", "rolebindings", [&](genericClient_t* client) {
                return Generic_createNamespacedResource(client, const_cast<char*>(ns.c_str()), const_cast<char*>(bindingBody.c_str()));
            });
            return binding.ok() || binding.status == 409;
        }

        bool K8sHandlers::createPodDisruptionBudget(const std::string& ns, const std::string& name,
                                                     int minAvailable, const std::map<std::string, std::string>& matchLabels) {
            nlohmann::json pdbObj = {
                {"apiVersion", "policy/v1"},
                {"kind", "PodDisruptionBudget"},
                {"metadata", {
                    {"name", name + "-pdb"},
                    {"namespace", ns}
                }},
                {"spec", {
                    {"minAvailable", minAvailable},
                    {"selector", {
                        {"matchLabels", matchLabels}
                    }}
                }}
            };

            const std::string body = pdbObj.dump();
            const auto result = callGeneric("policy", "v1", "poddisruptionbudgets", [&](genericClient_t* client) {
                return Generic_createNamespacedResource(client, const_cast<char*>(ns.c_str()), const_cast<char*>(body.c_str()));
            });
            return result.ok() || result.status == 409;
        }

        bool K8sHandlers::createIngress(const std::string& ns, const std::string& name,
                                        const Models::NetworkingConfig& netConfig) {
            if (!netConfig.enable_ingress || netConfig.ingress_host.empty()) {
                return true; // Not creating ingress is not an error
            }

            nlohmann::json ingressObj = {
                {"apiVersion", "networking.k8s.io/v1"},
                {"kind", "Ingress"},
                {"metadata", {
                    {"name", name + "-ingress"},
                    {"namespace", ns},
                    {"annotations", netConfig.ingress_annotations}
                }},
                {"spec", {
                    {"ingressClassName", netConfig.ingress_class.empty() ? "nginx" : netConfig.ingress_class},
                    {"rules", nlohmann::json::array({
                        {
                            {"host", netConfig.ingress_host},
                            {"http", {
                                {"paths", nlohmann::json::array({
                                    {
                                        {"path", "/"},
                                        {"pathType", "Prefix"},
                                        {"backend", {
                                            {"service", {
                                                {"name", name},
                                                {"port", {{"number", 443}}}
                                            }}
                                        }}
                                    }
                                })}
                            }}
                        }
                    })}
                }}
            };

            const std::string body = ingressObj.dump();
            const auto result = callGeneric("networking.k8s.io", "v1", "ingresses", [&](genericClient_t* client) {
                return Generic_createNamespacedResource(client, const_cast<char*>(ns.c_str()), const_cast<char*>(body.c_str()));
            });
            return result.ok() || result.status == 409;
        }

        nlohmann::json K8sHandlers::buildVClusterStatefulSet(const std::string& name, const std::string& ns,
                                                              const Models::VClusterConfig& config) {
            // Build container spec with resources and env
            nlohmann::json containerSpec = {
                {"name", "vcluster"},
                {"image", config.vcluster_image + ":" + config.vcluster_image_tag},
                {"args", nlohmann::json::array({
                    "--name=" + name,
                    "--service-account=" + config.security.service_account_name
                })},
                {"ports", nlohmann::json::array({
                    {{"containerPort", 8443}, {"name", "https"}},
                    {{"containerPort", std::stoi(config.monitoring.metrics_port)}, {"name", "metrics"}}
                })},
                {"volumeMounts", nlohmann::json::array({
                    {{"name", "data"}, {"mountPath", "/data"}}
                })}
            };

            // Add resource limits/requests if specified
            if (!config.resources.cpu_request.empty() || !config.resources.memory_request.empty()) {
                nlohmann::json resources = {{"requests", nlohmann::json::object()}};
                if (!config.resources.cpu_request.empty()) {
                    resources["requests"]["cpu"] = config.resources.cpu_request;
                }
                if (!config.resources.memory_request.empty()) {
                    resources["requests"]["memory"] = config.resources.memory_request;
                }
                if (!config.resources.cpu_limit.empty() || !config.resources.memory_limit.empty()) {
                    resources["limits"] = nlohmann::json::object();
                    if (!config.resources.cpu_limit.empty()) {
                        resources["limits"]["cpu"] = config.resources.cpu_limit;
                    }
                    if (!config.resources.memory_limit.empty()) {
                        resources["limits"]["memory"] = config.resources.memory_limit;
                    }
                }
                containerSpec["resources"] = resources;
            }

            // Add health checks if enabled
            if (config.monitoring.enable_health_checks) {
                containerSpec["livenessProbe"] = {
                    {"httpGet", {
                        {"path", "/healthz"},
                        {"port", 8443},
                        {"scheme", "HTTPS"}
                    }},
                    {"initialDelaySeconds", 30},
                    {"periodSeconds", config.monitoring.health_check_interval_seconds}
                };
                containerSpec["readinessProbe"] = {
                    {"httpGet", {
                        {"path", "/readyz"},
                        {"port", 8443},
                        {"scheme", "HTTPS"}
                    }},
                    {"initialDelaySeconds", 10},
                    {"periodSeconds", 10}
                };
            }

            // Build pod spec
            nlohmann::json podSpec = {
                {"serviceAccountName", config.security.service_account_name},
                {"containers", nlohmann::json::array({containerSpec})}
            };

            // Add node selector if specified
            if (!config.placement.node_selector.empty()) {
                podSpec["nodeSelector"] = config.placement.node_selector;
            }

            // Add tolerations if specified
            if (!config.placement.tolerations.is_null() && config.placement.tolerations.is_array()) {
                podSpec["tolerations"] = config.placement.tolerations;
            }

            // Add security context based on PSS
            if (config.security.pod_security_standard == "restricted") {
                podSpec["securityContext"] = {
                    {"runAsNonRoot", true},
                    {"runAsUser", 1000},
                    {"fsGroup", 1000},
                    {"seccompProfile", {{"type", "RuntimeDefault"}}}
                };
                containerSpec["securityContext"] = {
                    {"allowPrivilegeEscalation", false},
                    {"capabilities", {
                        {"drop", nlohmann::json::array({"ALL"})}
                    }}
                };
            }

            // Build StatefulSet
            nlohmann::json statefulSet = {
                {"apiVersion", "apps/v1"},
                {"kind", "StatefulSet"},
                {"metadata", {
                    {"name", name},
                    {"namespace", ns},
                    {"labels", {
                        {"app", name},
                        {"vcluster.loft.sh/managed-by", "nmc-server"},
                        {"app.kubernetes.io/name", "vcluster"},
                        {"app.kubernetes.io/instance", name}
                    }}
                }},
                {"spec", {
                    {"serviceName", name},
                    {"replicas", config.ha.replicas},
                    {"selector", {
                        {"matchLabels", {{"app", name}}}
                    }},
                    {"template", {
                        {"metadata", {
                            {"labels", {{"app", name}}}
                        }},
                        {"spec", podSpec}
                    }},
                    {"volumeClaimTemplates", nlohmann::json::array({
                        {
                            {"metadata", {{"name", "data"}}},
                            {"spec", {
                                {"accessModes", nlohmann::json::array({"ReadWriteOnce"})},
                                {"storageClassName", config.storage_class},
                                {"resources", {
                                    {"requests", {
                                        {"storage", config.resources.storage_request.empty() ? "5Gi" : config.resources.storage_request}
                                    }}
                                }}
                            }}
                        }
                    })}
                }}
            };

            // Add pod anti-affinity for HA
            if (config.ha.replicas > 1) {
                statefulSet["spec"]["template"]["spec"]["affinity"] = {
                    {"podAntiAffinity", {
                        {"preferredDuringSchedulingIgnoredDuringExecution", nlohmann::json::array({
                            {
                                {"weight", 100},
                                {"podAffinityTerm", {
                                    {"labelSelector", {
                                        {"matchLabels", {{"app", name}}}
                                    }},
                                    {"topologyKey", "kubernetes.io/hostname"}
                                }}
                            }
                        })}
                    }}
                };
            }

            return statefulSet;
        }

        nlohmann::json K8sHandlers::buildVClusterService(const std::string& name, const std::string& ns,
                                                          const Models::NetworkingConfig& netConfig) {
            nlohmann::json service = {
                {"apiVersion", "v1"},
                {"kind", "Service"},
                {"metadata", {
                    {"name", name},
                    {"namespace", ns},
                    {"labels", {
                        {"app", name},
                        {"vcluster.loft.sh/managed-by", "nmc-server"}
                    }}
                }},
                {"spec", {
                    {"type", netConfig.service_type},
                    {"selector", {{"app", name}}},
                    {"ports", nlohmann::json::array({
                        {
                            {"name", "https"},
                            {"port", 443},
                            {"targetPort", 8443},
                            {"protocol", "TCP"}
                        }
                    })}
                }}
            };

            return service;
        }

        std::string K8sHandlers::extractClusterIdentifierFromRequest(const httplib::Request& req) {
            if (req.matches.size() > 1) {
                return req.matches[1].str();
            }
            return "";
        }

        bool K8sHandlers::clusterMatchesFilter(const nlohmann::json& cluster, const std::string& filterName) {
            if (filterName.empty()) return true;
            std::string name = cluster.value("name", "");
            return name.find(filterName) != std::string::npos;
        }

        // ============================================================================
        // ENHANCED CREATE VCLUSTER HANDLER
        // ============================================================================

        void K8sHandlers::handleCreateVCluster(const httplib::Request& req, httplib::Response& res) {
            KubernetesCallScope apiClientLock(apiClientMutex, apiClient, kubernetesRequestTimeoutSeconds);
            try {
                const auto json_body = nlohmann::json::parse(req.body, nullptr, false);
                if (json_body.is_discarded() || !json_body.is_object()) {
                    return sendErrorResponse(res, 400, "Invalid JSON payload.");
                }

                // Parse and validate basic parameters (NMC-G06). Names flow into
                // Kubernetes REST paths and object names, so they must be
                // DNS-1123 labels.
                const std::string name = json_body.value("name", "");
                if (name.empty()) {
                    return sendErrorResponse(res, 400, "Missing required parameter: name.");
                }
                if (!isDnsLabel(name)) {
                    return sendErrorResponse(res, 400, "Invalid vcluster name: expected a DNS-1123 label (lower-case letters, digits and '-', at most 63 characters).");
                }
                const std::string vcluster_namespace = json_body.value("namespace", "vcluster-" + name);
                if (!isDnsLabel(vcluster_namespace)) {
                    return sendErrorResponse(res, 400, "Invalid namespace: expected a DNS-1123 label.");
                }

                // Parse full VClusterConfig
                Models::VClusterConfig config = Models::VClusterConfig::fromJson(json_body.value("config", nlohmann::json::object()));
                config.id = Utils::generateUniqueId("vc");
                config.vcluster_name = name;

                // Set default service account name if not specified
                if (config.security.service_account_name.empty()) {
                    config.security.service_account_name = name;
                }
                if (!isDnsLabel(config.security.service_account_name)) {
                    return sendErrorResponse(res, 400, "Invalid service_account_name: expected a DNS-1123 label.");
                }
                if (!vclusterImageAllowed(config.vcluster_image, config.vcluster_image_tag)) {
                    return sendErrorResponse(res, 400,
                                             "VCluster image '" + config.vcluster_image + ":" + config.vcluster_image_tag +
                                             "' is not allowed. Allowed repositories are set by NMC_VCLUSTER_ALLOWED_IMAGES.");
                }

                // Step 1: Create the namespace, or reuse one only if Continuum
                // created it. Accepting any existing namespace let a caller
                // place a wildcard Role inside, for example, the octobot
                // namespace and read its secrets.
                nlohmann::json namespaceObj = {
                    {"apiVersion", "v1"},
                    {"kind", "Namespace"},
                    {"metadata", {
                        {"name", vcluster_namespace},
                        {"labels", {
                            {"vcluster.loft.sh/managed-by", "nmc-server"},
                            {"app.kubernetes.io/managed-by", "nmc-server"}
                        }}
                    }}
                };
                const std::string namespaceBody = namespaceObj.dump();
                const auto nsCreate = callGeneric("", "v1", "namespaces", [&](genericClient_t* client) {
                    return Generic_createResource(client, namespaceBody.c_str());
                });
                bool createdNamespace = false;
                if (nsCreate.ok()) {
                    createdNamespace = true;
                } else if (nsCreate.status == 409) {
                    const auto existing = callGeneric("", "v1", "namespaces", [&](genericClient_t* client) {
                        return Generic_readResource(client, vcluster_namespace.c_str());
                    });
                    if (!existing.ok() || !isNmcManaged(existing.body)) {
                        return sendErrorResponse(res, 409,
                                                 "Namespace '" + vcluster_namespace +
                                                 "' already exists and is not managed by Continuum; choose another namespace.");
                    }
                } else {
                    return sendErrorResponse(res, 502,
                                             "Failed to create namespace for vcluster (Kubernetes HTTP " +
                                             std::to_string(nsCreate.status) + ").");
                }

                // Every later failure removes what this request created, so a
                // half-built vcluster is never reported as success.
                auto failAndRollBack = [&](const std::string& message, long upstreamStatus) {
                    std::string rollback = "nothing to roll back (namespace pre-existed)";
                    if (createdNamespace) {
                        const auto deleted = callGeneric("", "v1", "namespaces", [&](genericClient_t* client) {
                            return Generic_deleteResource(client, vcluster_namespace.c_str());
                        });
                        rollback = deleted.ok() || deleted.status == 404
                                   ? "namespace deletion requested"
                                   : "namespace deletion failed (Kubernetes HTTP " + std::to_string(deleted.status) + ")";
                    }
                    sendErrorResponse(res, 502, message + " (Kubernetes HTTP " + std::to_string(upstreamStatus) +
                                                "); rollback: " + rollback + ".");
                };

                // Step 2: Create ServiceAccount if enabled
                if (config.security.auto_create_service_account) {
                    if (!createServiceAccount(vcluster_namespace, config.security.service_account_name)) {
                        return failAndRollBack("Failed to create ServiceAccount", apiClient ? apiClient->response_code : 0);
                    }

                    // Step 3: Create RBAC resources
                    if (!createRBACResources(vcluster_namespace, config.security.service_account_name, config.security.rbac_roles)) {
                        return failAndRollBack("Failed to create RBAC resources", apiClient ? apiClient->response_code : 0);
                    }
                }

                // Step 4: Deploy vcluster StatefulSet
                const std::string stsBody = buildVClusterStatefulSet(name, vcluster_namespace, config).dump();
                const auto stsCreate = callGeneric("apps", "v1", "statefulsets", [&](genericClient_t* client) {
                    return Generic_createNamespacedResource(client, vcluster_namespace.c_str(), stsBody.c_str());
                });
                if (!stsCreate.ok() || !stsCreate.hasJsonBody) {
                    return failAndRollBack("Failed to create vcluster StatefulSet", stsCreate.status);
                }
                const auto& created_sts = stsCreate.body;

                // Step 5: Create service
                const std::string svcBody = buildVClusterService(name, vcluster_namespace, config.networking).dump();
                const auto svcCreate = callGeneric("", "v1", "services", [&](genericClient_t* client) {
                    return Generic_createNamespacedResource(client, vcluster_namespace.c_str(), svcBody.c_str());
                });
                if (!svcCreate.ok() && svcCreate.status != 409) {
                    return failAndRollBack("Failed to create vcluster Service", svcCreate.status);
                }

                // Step 6: Create Ingress if enabled
                if (config.networking.enable_ingress &&
                    !createIngress(vcluster_namespace, name, config.networking)) {
                    return failAndRollBack("Failed to create vcluster Ingress", apiClient ? apiClient->response_code : 0);
                }

                // Step 7: Create PodDisruptionBudget if HA is enabled
                if (config.ha.enable_pod_disruption_budget && config.ha.replicas > 1) {
                    std::map<std::string, std::string> matchLabels = {{"app", name}};
                    if (!createPodDisruptionBudget(vcluster_namespace, name, config.ha.min_available, matchLabels)) {
                        return failAndRollBack("Failed to create PodDisruptionBudget", apiClient ? apiClient->response_code : 0);
                    }
                }

                // Step 8: Build response
                Models::K8sCluster vcluster;
                vcluster.id = created_sts.contains("metadata") && created_sts["metadata"].is_object()
                              ? created_sts["metadata"].value("uid", config.id)
                              : config.id;
                vcluster.name = name;
                vcluster.region = "vcluster";
                vcluster.status = "Provisioning";
                vcluster.is_vcluster = true;
                vcluster.parent_cluster = basePath ? std::string(basePath) : "local";
                vcluster.vcluster_namespace = vcluster_namespace;
                vcluster.config_id = config.id;

                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    vclusterConfigsRef[config.id] = config;
                }
                if (scheduleStateSnapshot) {
                    scheduleStateSnapshot(static_cast<int64_t>(std::time(nullptr)) * 1000);
                }

                Models::CloudResponse apiResponse;
                apiResponse.success = true;
                apiResponse.message = "VCluster '" + name + "' created successfully with advanced configuration.";
                apiResponse.data = vcluster.toJsonString();

                // Add Tracey info if enabled
                if (config.tracey.enabled && !config.tracey.agent_id.empty()) {
                    apiResponse.data["tracey"] = {
                        {"enabled", true},
                        {"agent_id", config.tracey.agent_id},
                        {"status_addr", config.tracey.status_addr},
                        {"enforce_compliance", config.tracey.enforce_compliance}
                    };
                }

                sendJsonResponse(res, apiResponse);

            } catch (const std::exception& e) {
                sendErrorResponse(res, 500, "Server error: " + std::string(e.what()));
            }
        }

        // ============================================================================
        // TO BE CONTINUED IN NEXT PHASE...
        // ============================================================================
        // Lifecycle, monitoring, and configuration handlers will be implemented
        // in subsequent phases following the same patterns

    } // namespace Server
} // namespace NMC
