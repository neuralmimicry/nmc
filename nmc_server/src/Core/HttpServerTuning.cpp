// HttpServerTuning.cpp
// See HttpServerTuning.h for the rationale and configuration contract.

#include "HttpServerTuning.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>

#include <nlohmann/json.hpp>

namespace NMC::Server {

    namespace {

        int64_t envInt(const char* name, int64_t fallback, int64_t minValue, int64_t maxValue) {
            const char* raw = std::getenv(name);
            if (raw == nullptr || *raw == '\0') {
                return fallback;
            }
            char* end = nullptr;
            const long long parsed = std::strtoll(raw, &end, 10);
            if (end == raw || (end != nullptr && *end != '\0')) {
                std::cerr << "[WARN] Ignoring invalid " << name << "='" << raw << "'" << std::endl;
                return fallback;
            }
            return std::clamp<int64_t>(parsed, minValue, maxValue);
        }

        bool envBool(const char* name, bool fallback) {
            const char* raw = std::getenv(name);
            if (raw == nullptr || *raw == '\0') {
                return fallback;
            }
            std::string value(raw);
            std::transform(value.begin(), value.end(), value.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (value == "0" || value == "false" || value == "off" || value == "no") {
                return false;
            }
            if (value == "1" || value == "true" || value == "on" || value == "yes") {
                return true;
            }
            return fallback;
        }

        bool startsWith(std::string_view value, std::string_view prefix) {
            return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
        }

        bool endsWith(std::string_view value, std::string_view suffix) {
            return value.size() >= suffix.size() &&
                   value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
        }

        // Each worker thread serves one request at a time, so the slot a
        // request holds can live in thread-local storage between the pre- and
        // post-routing hooks.
        thread_local RouteBulkheads* tHeldOwner = nullptr;
        thread_local int tHeldDomain = -1;

        void releaseHeld() {
            if (tHeldOwner != nullptr && tHeldDomain >= 0) {
                tHeldOwner->release(tHeldDomain);
            }
            tHeldOwner = nullptr;
            tHeldDomain = -1;
        }

        int64_t steadyNowMs() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        // Default caps. They are deliberately small next to the pool: the
        // Kubernetes client serialises on one mutex (NMC-G03) and BMC actions
        // take a process-wide lock, so extra concurrency there only parks
        // more workers.
        struct DefaultDomain {
            const char* name;
            size_t limit;
        };
        constexpr std::array<DefaultDomain, 7> kDefaultDomains{{
                {"kubernetes", 16},        // /k8s/*, /vcluster/* (dashboard bursts fan out ~12 at once)
                {"k8s_liveness", 4},       // /k8s/node-resources (watchdog liveness path, private client)
                {"devices", 6},            // /devices/* (Redfish, IPMI, Turing Pi, DHCP, Home Assistant)
                {"providers", 8},          // /providers/*, /openshift/*, /openstack/*, /proxmox/*
                {"gail", 8},               // /gail/* upstream proxies
                {"upstream", 8},           // /aarnn/*, /github/*, Tracey agent control/deep-dive, /server/version, /auth/login
                {"recruit", 2},            // /node/recruit (ssh, scp, ansible)
        }};

        constexpr int kAnswerWaitSeconds = 2;

        /// A socket of this function only; no child process inherits it.
        class ProbeSocket {
        public:
            ProbeSocket() : fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
                if (fd_ >= 0) {
                    (void)::fcntl(fd_, F_SETFD, FD_CLOEXEC);
                }
            }
            ~ProbeSocket() {
                if (fd_ >= 0) {
                    ::close(fd_);
                }
            }
            ProbeSocket(const ProbeSocket&) = delete;
            ProbeSocket& operator=(const ProbeSocket&) = delete;
            int fd() const { return fd_; }

        private:
            int fd_;
        };

        /// 0 when a server could take the address for itself, else the errno.
        int tryAddress(const sockaddr_in& address) {
            const ProbeSocket probe;
            const int on = 1;
            if (probe.fd() < 0 ||
                ::setsockopt(probe.fd(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0 ||
                ::bind(probe.fd(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
                return errno;
            }
            return 0;
        }

        /// Empty when the kernel refuses a connection to the address, so that
        /// nobody listens there; else what was found instead.
        std::string whoListens(sockaddr_in address) {
            if (address.sin_addr.s_addr == htonl(INADDR_ANY)) {
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            }
            const ProbeSocket probe;
            int error = 0;
            if (probe.fd() < 0 || ::fcntl(probe.fd(), F_SETFL, O_NONBLOCK) != 0) {
                error = errno;
            } else if (::connect(probe.fd(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
                error = errno;
                if (error == EINPROGRESS) {
                    pollfd waiting{probe.fd(), POLLOUT, 0};
                    int ready = 0;
                    do {
                        ready = ::poll(&waiting, 1, kAnswerWaitSeconds * 1000);
                    } while (ready < 0 && errno == EINTR);
                    socklen_t length = sizeof(error);
                    if (ready == 0) {
                        return "no answer within " + std::to_string(kAnswerWaitSeconds) + " s, port not free";
                    }
                    if (ready < 0 || ::getsockopt(probe.fd(), SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
                        error = errno;
                    }
                }
            }
            if (error == ECONNREFUSED) {
                return {};
            }
            return error == 0 ? "a server answers on it"
                              : std::string("port not free, and the check who uses it failed: ") + std::strerror(error);
        }

    } // namespace

    HttpServerTuning HttpServerTuning::fromEnvironment(unsigned hardwareThreads, size_t reservedForBulkheads) {
        HttpServerTuning tuning;
        const int64_t cores = std::max<int64_t>(1, static_cast<int64_t>(hardwareThreads));
        const int64_t minimumThreads = static_cast<int64_t>(reservedForBulkheads) + 16;
        int64_t defaultThreads = std::clamp<int64_t>(cores * 4, 64, 512);
        defaultThreads = std::max(defaultThreads, minimumThreads);
        tuning.threads = static_cast<size_t>(envInt("NMC_HTTP_THREADS", defaultThreads, 4, 4096));
        if (static_cast<int64_t>(tuning.threads) < minimumThreads) {
            std::cerr << "[WARN] NMC_HTTP_THREADS=" << tuning.threads << " is below the bounded-domain total ("
                      << reservedForBulkheads << ") plus 16; slow domains can occupy every worker." << std::endl;
        }
        tuning.maxQueued = static_cast<size_t>(
                envInt("NMC_HTTP_MAX_QUEUED", static_cast<int64_t>(tuning.threads) * 4, 0, 65536));
        tuning.keepAliveSeconds = static_cast<time_t>(envInt("NMC_HTTP_KEEPALIVE_TIMEOUT_SECONDS", 2, 1, 60));
        tuning.keepAliveMaxRequests = static_cast<size_t>(envInt("NMC_HTTP_KEEPALIVE_MAX_REQUESTS", 100, 1, 10000));
        tuning.readTimeoutSeconds = static_cast<time_t>(envInt("NMC_HTTP_READ_TIMEOUT_SECONDS", 3, 1, 120));
        tuning.writeTimeoutSeconds = static_cast<time_t>(envInt("NMC_HTTP_WRITE_TIMEOUT_SECONDS", 5, 1, 300));
        tuning.deferAcceptSeconds = static_cast<int>(envInt("NMC_HTTP_DEFER_ACCEPT_SECONDS", 5, 0, 120));
        return tuning;
    }

    void HttpServerTuning::apply(httplib::Server& server) const {
        const size_t poolThreads = threads;
        const size_t poolQueue = maxQueued;
        server.new_task_queue = [poolThreads, poolQueue] {
            return new httplib::ThreadPool(poolThreads, poolQueue);
        };
        server.set_keep_alive_timeout(keepAliveSeconds);
        server.set_keep_alive_max_count(keepAliveMaxRequests);
        server.set_read_timeout(readTimeoutSeconds, 0);
        server.set_write_timeout(writeTimeoutSeconds, 0);
        setSocketOptions(server, false);
    }

    void HttpServerTuning::setSocketOptions(httplib::Server& server, bool shared) const {
        const int deferSeconds = deferAcceptSeconds;
        server.set_socket_options([deferSeconds, shared](socket_t sock) {
            const int on = 1;
            if (::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0 ||
                (shared && ::setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0)) {
                std::cerr << "[WARN] The options for the listening socket could not be set: "
                          << std::strerror(errno) << std::endl;
            }
#ifdef TCP_DEFER_ACCEPT
            if (deferSeconds > 0 &&
                ::setsockopt(sock, IPPROTO_TCP, TCP_DEFER_ACCEPT, &deferSeconds, sizeof(deferSeconds)) != 0) {
                std::cerr << "[WARN] TCP_DEFER_ACCEPT could not be enabled on the listening socket." << std::endl;
            }
#else
            (void)deferSeconds;
#endif
        });
    }

    bool HttpServerTuning::takePort(httplib::Server& server, const std::string& address, int port,
                                    std::string& why) const {
        const std::string name = "Port " + std::to_string(port) + " could not be taken: ";
        sockaddr_in wanted{};
        wanted.sin_family = AF_INET;
        wanted.sin_port = htons(static_cast<uint16_t>(port));
        if (::inet_pton(AF_INET, address.c_str(), &wanted.sin_addr) != 1) {
            why = name + "'" + address + "' is not an IPv4 address.";
            return false;
        }

        const int error = tryAddress(wanted);
        if (error != 0 && error != EADDRINUSE) {
            why = name + std::strerror(error) + ".";
            return false;
        }
        if (error == EADDRINUSE) {
            // Either a server has the port, or only connections are left that
            // an earlier server closed. Earlier versions shared their port,
            // and for about a minute the kernel gives the port of such a
            // connection only to a server that shares it too. That is safe
            // when nobody listens: the next server is refused all the same.
            const std::string found = whoListens(wanted);
            if (!found.empty()) {
                why = name + found + ".";
                return false;
            }
            std::cerr << "[INFO] Port " << port << " still has connections of an earlier server." << std::endl;
            setSocketOptions(server, true);
        }
        if (!server.bind_to_port(address, port)) {
            why = name + "another program holds it.";
            return false;
        }
        return true;
    }

    std::string HttpServerTuning::describe() const {
        std::ostringstream out;
        out << "threads=" << threads
            << " max_queued=" << maxQueued
            << " keep_alive=" << keepAliveSeconds << "s/" << keepAliveMaxRequests
            << " read_timeout=" << readTimeoutSeconds << "s"
            << " write_timeout=" << writeTimeoutSeconds << "s"
            << " defer_accept=" << deferAcceptSeconds << "s"
            << " listen_backlog=" << CPPHTTPLIB_LISTEN_BACKLOG;
        return out.str();
    }

    std::unique_ptr<RouteBulkheads> RouteBulkheads::fromEnvironment() {
        std::unique_ptr<RouteBulkheads> bulkheads(new RouteBulkheads());
        bulkheads->enabled_ = envBool("NMC_HTTP_BULKHEADS_ENABLED", true);
        bulkheads->wait_ = std::chrono::milliseconds(envInt("NMC_HTTP_BULKHEAD_WAIT_MS", 500, 0, 10000));
        for (const auto& entry : kDefaultDomains) {
            std::string variable = "NMC_HTTP_BULKHEAD_";
            for (const char* cursor = entry.name; *cursor != '\0'; ++cursor) {
                variable.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(*cursor))));
            }
            Domain domain;
            domain.name = entry.name;
            domain.limit = static_cast<size_t>(envInt(variable.c_str(), static_cast<int64_t>(entry.limit), 0, 4096));
            bulkheads->domains_.push_back(domain);
            bulkheads->slots_.push_back(std::make_unique<Slot>());
        }
        return bulkheads;
    }

    int RouteBulkheads::classify(std::string_view path) const {
        if (!enabled_) {
            return -1;
        }
        int domain = -1;
        if (path == "/k8s/node-resources") {
            domain = 1;
        } else if (startsWith(path, "/k8s/") || startsWith(path, "/vcluster/")) {
            domain = 0;
        } else if (startsWith(path, "/devices/")) {
            domain = 2;
        } else if (startsWith(path, "/providers/") || startsWith(path, "/openshift/") ||
                   startsWith(path, "/openstack/") || startsWith(path, "/proxmox/")) {
            domain = 3;
        } else if (startsWith(path, "/gail/")) {
            domain = 4;
        } else if (startsWith(path, "/aarnn/") || startsWith(path, "/github/") || path == "/server/version" ||
                   path == "/auth/login" || path == "/services/health/monitoring/auth/login" ||
                   (startsWith(path, "/tracey/agents/") && (endsWith(path, "/control") || endsWith(path, "/deepdive")))) {
            domain = 5;
        } else if (path == "/node/recruit") {
            domain = 6;
        }
        if (domain < 0 || domains_[static_cast<size_t>(domain)].limit == 0) {
            return -1;
        }
        return domain;
    }

    size_t RouteBulkheads::totalLimit() const {
        if (!enabled_) {
            return 0;
        }
        size_t total = 0;
        for (const auto& domain : domains_) {
            total += domain.limit;
        }
        return total;
    }

    bool RouteBulkheads::acquire(int domain) {
        auto& slot = *slots_[static_cast<size_t>(domain)];
        const size_t limit = domains_[static_cast<size_t>(domain)].limit;
        std::unique_lock<std::mutex> lock(slot.mutex);
        if (!slot.cv.wait_for(lock, wait_, [&] { return slot.inUse < limit; })) {
            slot.rejected.fetch_add(1);
            return false;
        }
        ++slot.inUse;
        return true;
    }

    void RouteBulkheads::release(int domain) {
        auto& slot = *slots_[static_cast<size_t>(domain)];
        {
            std::lock_guard<std::mutex> lock(slot.mutex);
            if (slot.inUse > 0) {
                --slot.inUse;
            }
        }
        slot.cv.notify_one();
    }

    size_t RouteBulkheads::inUse(int domain) const {
        auto& slot = *slots_[static_cast<size_t>(domain)];
        std::lock_guard<std::mutex> lock(slot.mutex);
        return slot.inUse;
    }

    uint64_t RouteBulkheads::rejected(int domain) const {
        return slots_[static_cast<size_t>(domain)]->rejected.load();
    }

    void RouteBulkheads::install(httplib::Server& server) {
        server.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
            // Safety net: if a previous request on this worker never reached
            // the post-routing hook, give its slot back now.
            releaseHeld();
            const int domain = classify(req.path);
            if (domain < 0) {
                return httplib::Server::HandlerResponse::Unhandled;
            }
            if (!acquire(domain)) {
                const auto& name = domains_[static_cast<size_t>(domain)].name;
                const int64_t nowMs = steadyNowMs();
                int64_t lastLog = lastRejectLogMs_.load();
                if (nowMs - lastLog >= 10000 && lastRejectLogMs_.compare_exchange_strong(lastLog, nowMs)) {
                    std::cerr << "[WARN] HTTP bulkhead '" << name << "' is full ("
                              << domains_[static_cast<size_t>(domain)].limit << " in use, "
                              << rejected(domain) << " refused so far); answering 503 for " << req.path << std::endl;
                }
                res.status = 503;
                res.set_header("Retry-After", "1");
                const nlohmann::json body = {
                        {"success", false},
                        {"message", "Continuum is busy with other '" + name + "' requests; retry shortly."},
                        {"data", {{"bulkhead", name}}}
                };
                res.set_content(body.dump(), "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }
            tHeldOwner = this;
            tHeldDomain = domain;
            return httplib::Server::HandlerResponse::Unhandled;
        });
        server.set_post_routing_handler([](const httplib::Request&, httplib::Response&) {
            releaseHeld();
        });
    }

} // namespace NMC::Server
