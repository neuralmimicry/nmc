#include <thread>
#include <atomic>
#include <chrono>
#include <iostream>
#include <httplib.h>
#include "APIRoutes.h"   // Our route handler class
#include "VersionCheck.h"
#include "K8sHandlers.h"
#include "HttpServerTuning.h"
#include <string>
#include <vector>        // Required for std::vector
#include <algorithm>     // Required for std::find
#include <cctype>
#include <exception>
#include <cstdlib>
#include <regex>         // For catching std::regex_error
#include <filesystem>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <fstream>
#include <nlohmann/json.hpp>
#include <kubernetes/include/apiClient.h>      // for apiClient_t, apiClient_create_with_base_path()
#include <kubernetes/api/CoreV1API.h>          // for CoreV1API_listNode, v1_node_list_free()
#include <kubernetes/config/kube_config.h>

static std::atomic<bool> k8sHealthy{false};

namespace {
    bool envFlagEnabled(const char* value, bool defaultValue = true) {
        if (!value || !*value) {
            return defaultValue;
        }

        std::string normalized(value);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });

        if (normalized == "0" || normalized == "false" || normalized == "off" || normalized == "no") {
            return false;
        }
        if (normalized == "1" || normalized == "true" || normalized == "on" || normalized == "yes") {
            return true;
        }
        return defaultValue;
    }

    bool k8sHealthMonitorEnabled() {
        const char* value = std::getenv("NMC_K8S_HEALTH_MONITOR");
        if (!value || !*value) {
            value = std::getenv("NM_K8S_HEALTH_MONITOR");
        }
        return envFlagEnabled(value, true);
    }

    std::string resolveLogFilePath() {
        const char* logPathEnv = std::getenv("NMC_LOG_FILE");
        if (logPathEnv && *logPathEnv) {
            return logPathEnv;
        }
        return "logs/nmc_server.log";
    }

    void ensureLogDirectoryExists(const std::string& logPath) {
        const std::filesystem::path path(logPath);
        const std::filesystem::path parent = path.parent_path();
        if (parent.empty()) {
            return;
        }

        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }
}

struct K8sClientConfig {
    char* basePath = nullptr;
    sslConfig_t* sslConfig = nullptr;
    list_t* apiKeys = nullptr;
};

// A start that does not happen: says why in the log and on the terminal.
static int refuseStart(const std::string& why) {
    spdlog::critical("The server does not start: {}", why);
    std::cerr << "[ERROR] The server does not start: " << why << std::endl;
    return EXIT_FAILURE;
}

static void freeK8sClientConfig(K8sClientConfig& cfg) {
    if (cfg.basePath || cfg.sslConfig || cfg.apiKeys) {
        free_client_config(cfg.basePath, cfg.sslConfig, cfg.apiKeys);
        cfg.basePath = nullptr;
        cfg.sslConfig = nullptr;
        cfg.apiKeys = nullptr;
    }
}

static apiClient_t* createK8sClientFromKubeconfig(K8sClientConfig& cfg) {
    const int rc = load_kube_config(&cfg.basePath, &cfg.sslConfig, &cfg.apiKeys, nullptr);
    if (rc != 0) {
        spdlog::warn("Unable to load Kubernetes kubeconfig (rc={}); disabling health monitor", rc);
        return nullptr;
    }

    apiClient_t* client = apiClient_create_with_base_path(cfg.basePath, cfg.sslConfig, cfg.apiKeys);
    if (!client) {
        spdlog::warn("Unable to create Kubernetes client from kubeconfig; disabling health monitor");
        freeK8sClientConfig(cfg);
    }
    return client;
}

void monitorK8sHealth(apiClient_t* client) {
    bool last = true;
    while (true) {
        bool ok = true;
        v1_node_list_t* node_list = nullptr;
        // prepare local params
        char* pretty               = nullptr;
        int   allowWatchBookmarks  = 0;
        char* _continue            = nullptr;
        char* fieldSelector        = nullptr;
        char* labelSelector        = nullptr;
        int   limit                = 1;
        char* resourceVersion      = nullptr;
        char* resourceVersionMatch = nullptr;
        int   sendInitialEvents    = 0;
        int   timeoutSeconds       = 0;
        int   watch                = 0;

        try {
            node_list = CoreV1API_listNode(
                client,
                pretty,
                &allowWatchBookmarks,
                _continue,
                fieldSelector,
                labelSelector,
                &limit,
                resourceVersion,
                resourceVersionMatch,
                &sendInitialEvents,
                &timeoutSeconds,
                &watch
            );
        }
        catch (...) {
            ok = false;
        }
        if (node_list) {
           v1_node_list_free(node_list);
        }
        else {
           ok = false;
        }
        if (ok != last) {
            k8sHealthy.store(ok);
            if (ok) spdlog::info("K8s API is healthy again");
            else    spdlog::warn("K8s API is DOWN — marking degraded");
            last = ok;
        }
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }
}

// Load a simple JSON config with keys "server", "port", "token"
static void loadConfigFromFile(const std::string &path) {
    std::ifstream in{path};
    if (!in) {
        spdlog::critical("Unable to open Kubernetes config file '{}'", path);
        std::exit(1);
    }
    nlohmann::json cfg;
    in >> cfg;
    if (cfg.contains("server")) {
        setenv("KUBERNETES_SERVICE_HOST",
            cfg["server"].get<std::string>().c_str(), 1);
    }
    if (cfg.contains("port")) {
        auto p = std::to_string(cfg["port"].get<int>());
        setenv("KUBERNETES_SERVICE_PORT", p.c_str(), 1);
    }
    if (cfg.contains("token")) {
        setenv("KUBERNETES_SERVICEACCOUNT_TOKEN",
            cfg["token"].get<std::string>().c_str(), 1);
    }
}

// Custom terminate handler to catch any uncaught std::regex_error
void myTerminate() {
    if (auto ep = std::current_exception()) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::regex_error& ex) {
            std::cerr << "Fatal regex_error: " << ex.what() << std::endl;
        } catch (const std::exception& ex) {
            std::cerr << "Fatal exception: " << ex.what() << std::endl;
        } catch (...) {
            std::cerr << "Fatal unknown exception" << std::endl;
        }
    } else {
        std::cerr << "Terminated without an active exception" << std::endl;
    }
    std::_Exit(EXIT_FAILURE);
}

int main(int argc, char* argv[]) {
    // Phase 1: initialize structured logging before any subsystem starts.
    const std::string logFilePath = resolveLogFilePath();
    ensureLogDirectoryExists(logFilePath);
    auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
        logFilePath,            // log file path
        1048576 * 5,            // max file size = 5 MiB
        3                       // max rotated files
    );
    auto logger = std::make_shared<spdlog::logger>("nmc", file_sink);
    spdlog::set_default_logger(logger);
    spdlog::set_level(spdlog::level::debug);    // log debug+ messages
    spdlog::flush_on(spdlog::level::info);      // flush on info or higher

    // Install custom terminate handler
    std::set_terminate(myTerminate);

    try {
        // Before any thread, file or client exists: a refused start must have
        // nothing to stop or to save.
        NMC::Server::K8sHandlers::checkSettings();

        // Before anything is started: where to listen.
        const char* host = "0.0.0.0"; // Listen on all available network interfaces
        int port = 8080;

        // Optional listener override.
        std::vector<std::string> args(argv + 1, argv + argc); // Convert argv to vector for easier parsing

        for (size_t i = 0; i < args.size(); ++i) {
            if (args[i] == "--port" || args[i] == "-p") {
                if (i + 1 < args.size()) {
                    try {
                        port = std::stoi(args[i + 1]);
                        // Basic port validation
                        if (port <= 0 || port > 65535) {
                            return refuseStart("Invalid port number " + std::to_string(port) + ". Must be 1-65535.");
                        }
                        i++; // Skip the next argument as it's the port value
                    } catch (const std::exception& e) {
                        return refuseStart(std::string("Invalid value for --port: ") + e.what());
                    }
                } else {
                    return refuseStart("--port argument requires a value");
                }
            }
            // Add other command-line arguments parsing here if needed in the future
        }

        const char* authModeEnv = std::getenv("NMC_AUTH_MODE");
        const std::string authMode = authModeEnv ? std::string(authModeEnv) : "token";
        if (authMode == "off") {
            spdlog::warn("NMC_AUTH_MODE=off. API authentication is disabled.");
        } else if (authMode == "token") {
            const char* authTokenEnv = std::getenv("NMC_AUTH_TOKEN");
            if (!authTokenEnv || std::string(authTokenEnv).empty()) {
                spdlog::warn("NMC_AUTH_TOKEN is not set. API authentication is disabled.");
            }
        } else if (authMode == "oidc") {
            const char* introspection = std::getenv("NMC_OIDC_INTROSPECTION_URL");
            if (!introspection || std::string(introspection).empty()) {
                spdlog::warn("NMC_OIDC_INTROSPECTION_URL is not set. OIDC authentication will fail closed.");
            }
        }

        const auto releaseInfo = NMC::Server::VersionCheck::checkLatestRelease();
        spdlog::info("nmc_server version {}", releaseInfo.currentVersion);
        if (releaseInfo.checkSucceeded) {
            if (releaseInfo.updateAvailable) {
                spdlog::warn("New release available: {} (current: {}).",
                             releaseInfo.latestVersion,
                             releaseInfo.currentVersion);
            } else {
                spdlog::info("Release check: current version is up to date (latest: {}).",
                             releaseInfo.latestVersion);
            }
        } else {
            spdlog::warn("Release check failed: {}", releaseInfo.message);
        }

        // Phase 2: resolve Kubernetes config source.
        // Priority: explicit --kubeconfig > explicit --config > env vars > ~/.nmc/config.json
        std::string cfgPath;
        std::string kubeconfigPath;
        bool useConfigFile = false;
        bool useKubeConfig = false;

        // scan for -k and -c before we parse --port below
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if ((a == "-k" || a == "--kubeconfig") && i + 1 < argc) {
                kubeconfigPath = argv[++i];
                useKubeConfig = true;
            }
            else if ((a == "-c" || a == "--config") && i + 1 < argc) {
                cfgPath = argv[++i];
                useConfigFile = true;
            }
        }

        if (useKubeConfig) {
            // Highest precedence: use kubeconfig file
            setenv("KUBECONFIG", kubeconfigPath.c_str(), 1);
            spdlog::info("Using kubeconfig file '{}'", kubeconfigPath);
        }
        else if (useConfigFile) {
            // Next: explicit config file
            spdlog::info("Loading Kubernetes config from '{}'", cfgPath);
            loadConfigFromFile(cfgPath);
        }
        else {
            // No override flags: check env
            if (getenv("KUBECONFIG") ||
                getenv("KUBERNETES_SERVICE_HOST")) {
                spdlog::info("Using Kubernetes env variables");
            } else {
                // fallback to ~/.nmc/config.json
                auto home = getenv("HOME") ? getenv("HOME") : "";
                std::string defaultCfg = std::string(home) + "/.nmc/config.json";
                spdlog::info("No K8s env vars found; loading '{}'", defaultCfg);
                loadConfigFromFile(defaultCfg);
            }
        }
        spdlog::info("Starting NMC server initialization");
        // Phase 3: lock the saved state and take the port. Until then nothing
        // has read or changed the state and no thread runs, so a second server
        // ends here without a trace. From the port on the kernel holds new
        // connections; they are answered once everything is ready.
        std::string whyNot;
        if (!NMC::Server::APIRoutes::lockStateFiles(whyNot)) {
            return refuseStart(whyNot);
        }

        httplib::Server svr; // Create an HTTP server instance

        // Bounded worker pool, short keep-alive/read timeouts and per-domain
        // bulkheads (NMC-G01): idle sockets and slow dependencies can no
        // longer occupy every worker and stall /health with everything else.
        auto routeBulkheads = NMC::Server::RouteBulkheads::fromEnvironment();
        const auto httpTuning = NMC::Server::HttpServerTuning::fromEnvironment(
                std::thread::hardware_concurrency(), routeBulkheads->totalLimit());
        httpTuning.apply(svr);
        if (!httpTuning.takePort(svr, host, port, whyNot)) {
            return refuseStart(whyNot);
        }
        const auto portTaken = std::chrono::steady_clock::now();
        spdlog::info("Port {} taken; loading the saved state", port);

        // Phase 4: initialize Kubernetes C client globals and register the API
        // routes, which loads the saved state and starts the workers.
        K8sClientConfig k8sConfig{};
        apiClient_setupGlobalEnv();
        apiClient_t* k8s = createK8sClientFromKubeconfig(k8sConfig);
        spdlog::info("Kubernetes C client global environment set up");

        NMC::Server::APIRoutes apiRoutes(svr);

        routeBulkheads->install(svr);
        spdlog::info("HTTP server tuning: {}", httpTuning.describe());
        for (const auto& domain : routeBulkheads->domains()) {
            spdlog::info("HTTP bulkhead {}: limit {}", domain.name,
                         routeBulkheads->enabled() && domain.limit > 0 ? std::to_string(domain.limit) : std::string("unbounded"));
        }

        // The health-monitor thread has no end, so it starts only when nothing
        // can stop the start any more.
        const bool monitorEnabled = k8sHealthMonitorEnabled();
        if (k8s && monitorEnabled) {
            std::thread monitorThread(monitorK8sHealth, k8s);
            monitorThread.detach();
        } else if (k8s) {
            spdlog::info("K8s health monitor disabled by NMC_K8S_HEALTH_MONITOR.");
            apiClient_free(k8s);
            k8s = nullptr;
            freeK8sClientConfig(k8sConfig);
        } else {
            k8sHealthy.store(false);
            spdlog::warn("K8s health monitor is disabled due to Kubernetes client initialization failure");
        }

        spdlog::info("NMC Server listening on http://{}:{}, {} ms after it took the port", host, port,
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - portTaken).count());
        spdlog::info("Press Ctrl+C to stop the server");

        // Phase 5: blocking serve loop.
        if (!svr.listen_after_bind()) {
            spdlog::critical("The server on {}:{} stopped listening", host, port);
            if (k8s) {
                apiClient_free(k8s);
            }
            freeK8sClientConfig(k8sConfig);
            apiClient_unsetupGlobalEnv();
            return EXIT_FAILURE;
        }

        // Phase 6: teardown global Kubernetes client resources after server shutdown.
        if (k8s) {
            apiClient_free(k8s);
        }
        freeK8sClientConfig(k8sConfig);
        apiClient_unsetupGlobalEnv();
        spdlog::info("Kubernetes C client global environment torn down");

        return EXIT_SUCCESS;

    } catch (const std::regex_error& ex) {
        spdlog::critical("Caught regex_error: {}", ex.what());
        spdlog::critical("Shutting down due to invalid regex usage");
        return EXIT_FAILURE;
    } catch (const std::exception& ex) {
        return refuseStart(ex.what());
    } catch (...) {
        spdlog::critical("Unknown fatal error encountered");
        return EXIT_FAILURE;
    }
}
