// RefusedRequestLog.h
// The log line for a request that was refused because the caller's
// service_access level is too low.
//
// The line names the account, the method, the route as registered and the
// two levels. It never holds the path as sent, so no id or query text gets
// into it, and no token, header or body.
#pragma once

#include "BoundedLruCache.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace NMC::Server {

    struct RefusedRequest {
        std::string account;
        std::string method;
        std::string route;         // the registered path or regex; "" when no rule matched
        std::string serviceKey;
        std::string requiredLevel;
        std::string heldLevel;
    };

    class RefusedRequestLog {
    public:
        // The same refusal (account, method, route and levels) is written at
        // most once in this time. A client that retries in a loop then adds
        // six lines an hour for each route, and a refusal still shows up
        // while its cause is being looked at. The next line for it says how
        // many were left out.
        static constexpr std::chrono::minutes repeatAfter{10};

        // How many different refusals are remembered, the least recent one
        // is forgotten first. One account can cause a few hundred at most
        // (one for each route and method), so this holds several accounts
        // that try every route, in a few megabytes at the most.
        static constexpr size_t remembered = 1024;

        // Longest account name written, in bytes. An e-mail address has at
        // most 254.
        static constexpr size_t longestAccount = 256;

        // The line to write for this refusal, without the line break at its
        // end, or nothing when the same refusal was written recently. The
        // fields are JSON in plain ASCII, so a line break or any other
        // control character in a name is escaped and cannot start a new line.
        std::optional<std::string> lineFor(const RefusedRequest& request,
                                           std::chrono::steady_clock::time_point now);

    private:
        struct Written {
            std::chrono::steady_clock::time_point at;
            uint64_t leftOut = 0;
        };

        std::mutex mutex_;
        BoundedLruCache<Written> written_{remembered};
    };

} // namespace NMC::Server
