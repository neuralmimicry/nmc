// HttpServerTuning.h
// Worker-pool sizing, connection timeouts and per-domain bulkheads for the
// cpp-httplib server (NMC-G01).
//
// cpp-httplib runs every accepted connection on one worker thread from a
// fixed pool, and a worker stays with its connection while it waits for the
// next keep-alive request. With the library defaults (max(8, cores - 1)
// workers, 5 s keep-alive, listen backlog 5) a handful of idle browser
// sockets plus a few slow handlers (Kubernetes, ipmitool, provider CLIs,
// upstream proxies) occupied every worker, and every route, including
// /health, stalled for about 5 s at once.
//
// This module fixes the parts of that:
// - HttpServerTuning sizes the pool from configuration and hardware,
//   shortens keep-alive and read timeouts, and defers accept() until a
//   client has sent data (the listen backlog is raised at compile time via
//   CPPHTTPLIB_LISTEN_BACKLOG, see CMakeLists.txt);
// - RouteBulkheads caps how many workers each slow domain may hold at once,
//   so a stalled dependency can never take the workers that fast routes
//   need. Over the cap a request waits briefly and then fails fast with 503
//   and Retry-After instead of queueing.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <httplib.h>

namespace NMC::Server {

    /// Server-wide connection settings. Every value can be overridden through
    /// the environment variable named next to it.
    struct HttpServerTuning {
        size_t threads{64};            ///< NMC_HTTP_THREADS
        size_t maxQueued{256};         ///< NMC_HTTP_MAX_QUEUED (accepted sockets waiting for a worker)
        time_t keepAliveSeconds{2};    ///< NMC_HTTP_KEEPALIVE_TIMEOUT_SECONDS
        size_t keepAliveMaxRequests{100}; ///< NMC_HTTP_KEEPALIVE_MAX_REQUESTS
        time_t readTimeoutSeconds{3};  ///< NMC_HTTP_READ_TIMEOUT_SECONDS
        time_t writeTimeoutSeconds{5}; ///< NMC_HTTP_WRITE_TIMEOUT_SECONDS
        /// NMC_HTTP_DEFER_ACCEPT_SECONDS (Linux TCP_DEFER_ACCEPT; 0 disables).
        /// The kernel hands a connection to accept() only once the client has
        /// sent data, so sockets that connect and then stay silent (browser
        /// pre-connects, port scanners, a deliberate idle-socket attack) never
        /// occupy a worker while they wait.
        int deferAcceptSeconds{5};

        /// Reads the environment. The default pool is max(64, 4 x cores),
        /// capped at 512, and never smaller than @p reservedForBulkheads + 16
        /// so the bounded slow domains always leave workers for everything
        /// else. The queue defaults to 4 x threads; beyond it new connections
        /// are closed immediately rather than waiting unboundedly.
        static HttpServerTuning fromEnvironment(unsigned hardwareThreads, size_t reservedForBulkheads);

        /// Applies the settings and installs the bounded thread pool.
        void apply(httplib::Server& server) const;

        /// Takes @p port for @p server, after apply(). From here on the kernel
        /// holds new connections until the server listens. Returns false with
        /// the reason in @p why when the port is not free. @p address is an
        /// IPv4 address; 0.0.0.0 is all of them.
        ///
        /// The port belongs to this server alone: the library would share it
        /// with any other server of the same user (SO_REUSEPORT), and each
        /// would then answer a part of the requests from its own state.
        bool takePort(httplib::Server& server, const std::string& address, int port, std::string& why) const;

        std::string describe() const;

    private:
        void setSocketOptions(httplib::Server& server, bool shared) const;
    };

    /// Concurrency caps for slow route domains.
    class RouteBulkheads {
    public:
        struct Domain {
            std::string name;
            size_t limit{0};
        };

        /// Builds the default domains and applies NMC_HTTP_BULKHEAD_<NAME>
        /// overrides (0 disables a domain's cap). NMC_HTTP_BULKHEADS_ENABLED=false
        /// disables every cap. NMC_HTTP_BULKHEAD_WAIT_MS (default 500) is how
        /// long a request may wait for a slot before it is refused. The wait
        /// itself holds a worker, so it is kept short.
        static std::unique_ptr<RouteBulkheads> fromEnvironment();

        /// Domain index for @p path, or -1 when the route is not bounded.
        /// Fast in-memory routes (/health, /tracey/* views, auth/session,
        /// dashboard assets) are never bounded.
        int classify(std::string_view path) const;

        /// Installs pre/post-routing hooks on @p server. The pre-routing hook
        /// runs before authentication and before the body is read, so a
        /// saturated domain costs a caller only the wait, never a worker for
        /// the length of a slow upstream call.
        void install(httplib::Server& server);

        /// Sum of the caps of enabled domains (used to size the pool).
        size_t totalLimit() const;
        const std::vector<Domain>& domains() const { return domains_; }
        bool enabled() const { return enabled_; }

        /// Tries to take a slot in @p domain, waiting at most the configured
        /// wait. Returns false when the domain stays full.
        bool acquire(int domain);
        void release(int domain);
        size_t inUse(int domain) const;
        uint64_t rejected(int domain) const;

        RouteBulkheads(const RouteBulkheads&) = delete;
        RouteBulkheads& operator=(const RouteBulkheads&) = delete;

    private:
        RouteBulkheads() = default;

        struct Slot {
            std::mutex mutex;
            std::condition_variable cv;
            size_t inUse{0};
            std::atomic<uint64_t> rejected{0};
        };

        std::vector<Domain> domains_;
        std::vector<std::unique_ptr<Slot>> slots_;
        std::chrono::milliseconds wait_{500};
        bool enabled_{true};
        std::atomic<int64_t> lastRejectLogMs_{0};
    };

} // namespace NMC::Server
