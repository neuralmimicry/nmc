// RefusedRequestLog.cpp
#include "RefusedRequestLog.h"

#include <nlohmann/json.hpp>

namespace NMC::Server {

    std::optional<std::string> RefusedRequestLog::lineFor(const RefusedRequest& request,
                                                          std::chrono::steady_clock::time_point now) {
        nlohmann::ordered_json fields = {
                {"account", request.account.substr(0, longestAccount)},
                {"method", request.method},
                {"route", request.route.empty() ? "(no rule)" : request.route},
                {"required", request.serviceKey + ":" + request.requiredLevel},
                {"held", request.serviceKey + ":" + request.heldLevel}
        };
        const auto line = [&fields] {
            return "[WARN] authz refused: "
                   + fields.dump(-1, ' ', true, nlohmann::ordered_json::error_handler_t::replace);
        };
        const std::string key = line();

        uint64_t leftOut = 0;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (auto previous = written_.get(key)) {
                if (now - previous->at < repeatAfter) {
                    ++previous->leftOut;
                    written_.put(key, *previous);
                    return std::nullopt;
                }
                leftOut = previous->leftOut;
            }
            written_.put(key, {now, 0});
        }
        if (leftOut > 0) {
            fields["left_out"] = leftOut;
        }
        return line();
    }

} // namespace NMC::Server
