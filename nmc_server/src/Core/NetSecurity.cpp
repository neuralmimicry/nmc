// NetSecurity.cpp
// See NetSecurity.h for the contract of each helper.

#include "NetSecurity.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace NMC::Server::NetSecurity {

    namespace {

        /// Upper bound on resolver helper threads that may be outstanding at
        /// once. A stalled resolver must not turn every caller into a new
        /// thread; beyond this bound lookups fail fast instead.
        constexpr int kMaxOutstandingLookups = 32;
        std::atomic<int> gOutstandingLookups{0};

        std::string trimCopy(std::string_view value) {
            size_t begin = 0;
            size_t end = value.size();
            while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) {
                ++begin;
            }
            while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
                --end;
            }
            return std::string(value.substr(begin, end - begin));
        }

        /// Parses an IPv4 or IPv6 literal into a 16-byte IPv6 form (IPv4 is
        /// mapped to ::ffff:a.b.c.d). Returns false for anything else.
        bool toMapped(std::string_view literal, std::array<uint8_t, 16>& out, bool& wasIpv4) {
            const std::string text(literal);
            in_addr v4{};
            if (::inet_pton(AF_INET, text.c_str(), &v4) == 1) {
                out.fill(0);
                out[10] = 0xFF;
                out[11] = 0xFF;
                std::memcpy(out.data() + 12, &v4.s_addr, 4);
                wasIpv4 = true;
                return true;
            }
            in6_addr v6{};
            if (::inet_pton(AF_INET6, text.c_str(), &v6) == 1) {
                std::memcpy(out.data(), v6.s6_addr, 16);
                wasIpv4 = false;
                return true;
            }
            return false;
        }

        bool prefixMatches(const std::array<uint8_t, 16>& address, const CidrBlock& block) {
            int remaining = block.prefixBits;
            for (size_t i = 0; i < 16 && remaining > 0; ++i) {
                const int bits = std::min(remaining, 8);
                const uint8_t mask = static_cast<uint8_t>(0xFFU << (8 - bits));
                if ((address[i] & mask) != (block.network[i] & mask)) {
                    return false;
                }
                remaining -= bits;
            }
            return true;
        }

        struct LookupState {
            std::mutex mutex;
            std::condition_variable cv;
            bool done{false};
            ResolveResult result;
        };

        ResolveResult resolveBlocking(const std::string& host) {
            ResolveResult result;
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_flags = AI_ADDRCONFIG;
            addrinfo* list = nullptr;
            const int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &list);
            if (rc != 0 || list == nullptr) {
                result.error = std::string("DNS lookup failed: ") + ::gai_strerror(rc);
                if (list != nullptr) {
                    ::freeaddrinfo(list);
                }
                return result;
            }
            std::set<std::string> seen;
            char buffer[INET6_ADDRSTRLEN]{};
            for (addrinfo* cursor = list; cursor != nullptr; cursor = cursor->ai_next) {
                const void* source = nullptr;
                if (cursor->ai_family == AF_INET) {
                    source = &reinterpret_cast<sockaddr_in*>(cursor->ai_addr)->sin_addr;
                } else if (cursor->ai_family == AF_INET6) {
                    source = &reinterpret_cast<sockaddr_in6*>(cursor->ai_addr)->sin6_addr;
                } else {
                    continue;
                }
                if (::inet_ntop(cursor->ai_family, source, buffer, sizeof(buffer)) == nullptr) {
                    continue;
                }
                const std::string text(buffer);
                if (seen.insert(text).second) {
                    result.addresses.push_back(text);
                }
            }
            ::freeaddrinfo(list);
            result.ok = !result.addresses.empty();
            if (!result.ok) {
                result.error = "DNS lookup returned no usable addresses.";
            }
            return result;
        }

    } // namespace

    bool CidrAllowlist::parse(std::string_view spec, std::string& error) {
        error.clear();
        std::string token;
        auto flush = [&]() -> bool {
            const std::string entry = trimCopy(token);
            token.clear();
            if (entry.empty()) {
                return true;
            }
            const auto slash = entry.find('/');
            const std::string addressText = entry.substr(0, slash);
            CidrBlock block;
            bool wasIpv4 = false;
            if (!toMapped(addressText, block.network, wasIpv4)) {
                error = "invalid CIDR address '" + entry + "'";
                return false;
            }
            int prefix = wasIpv4 ? 32 : 128;
            if (slash != std::string::npos) {
                const std::string prefixText = entry.substr(slash + 1);
                if (prefixText.empty() || prefixText.size() > 3 ||
                    !std::all_of(prefixText.begin(), prefixText.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                    error = "invalid CIDR prefix in '" + entry + "'";
                    return false;
                }
                prefix = std::stoi(prefixText);
                if (prefix > (wasIpv4 ? 32 : 128)) {
                    error = "CIDR prefix out of range in '" + entry + "'";
                    return false;
                }
            }
            block.prefixBits = wasIpv4 ? prefix + 96 : prefix;
            block.text = addressText + "/" + std::to_string(prefix);
            blocks_.push_back(std::move(block));
            return true;
        };

        for (const char ch : spec) {
            if (ch == ',' || ch == ';' || std::isspace(static_cast<unsigned char>(ch))) {
                if (!flush()) {
                    return false;
                }
                continue;
            }
            token.push_back(ch);
        }
        return flush();
    }

    bool CidrAllowlist::containsAddress(std::string_view ipLiteral) const {
        std::array<uint8_t, 16> address{};
        bool wasIpv4 = false;
        if (!toMapped(trimCopy(ipLiteral), address, wasIpv4)) {
            return false;
        }
        return std::any_of(blocks_.begin(), blocks_.end(),
                           [&](const CidrBlock& block) { return prefixMatches(address, block); });
    }

    std::string CidrAllowlist::describe() const {
        std::string out;
        for (const auto& block : blocks_) {
            if (!out.empty()) {
                out += ",";
            }
            out += block.text;
        }
        return out;
    }

    bool isIpLiteral(std::string_view value) {
        std::array<uint8_t, 16> ignored{};
        bool wasIpv4 = false;
        return toMapped(value, ignored, wasIpv4);
    }

    ResolveResult resolveHost(const std::string& host, int timeoutMs) {
        ResolveResult immediate;
        const std::string trimmed = trimCopy(host);
        if (trimmed.empty()) {
            immediate.error = "empty host";
            return immediate;
        }
        if (isIpLiteral(trimmed)) {
            immediate.ok = true;
            immediate.addresses.push_back(trimmed);
            return immediate;
        }

        if (gOutstandingLookups.fetch_add(1) >= kMaxOutstandingLookups) {
            gOutstandingLookups.fetch_sub(1);
            immediate.error = "DNS resolver is saturated; refusing to queue another lookup.";
            return immediate;
        }

        auto state = std::make_shared<LookupState>();
        try {
            std::thread([state, trimmed]() {
                ResolveResult resolved = resolveBlocking(trimmed);
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->result = std::move(resolved);
                    state->done = true;
                }
                state->cv.notify_all();
                gOutstandingLookups.fetch_sub(1);
            }).detach();
        } catch (const std::exception& e) {
            gOutstandingLookups.fetch_sub(1);
            immediate.error = std::string("could not start DNS lookup: ") + e.what();
            return immediate;
        }

        std::unique_lock<std::mutex> lock(state->mutex);
        const auto deadline = std::chrono::milliseconds(std::max(1, timeoutMs));
        if (!state->cv.wait_for(lock, deadline, [&state] { return state->done; })) {
            ResolveResult timedOut;
            timedOut.timedOut = true;
            timedOut.error = "DNS lookup timed out after " + std::to_string(std::max(1, timeoutMs)) + " ms.";
            return timedOut;
        }
        return state->result;
    }

    PinnedAddress pinToAllowlist(const std::string& host, const CidrAllowlist& allowlist, int timeoutMs) {
        PinnedAddress pinned;
        if (allowlist.empty()) {
            pinned.reason = "no CIDR allowlist is configured";
            return pinned;
        }
        const ResolveResult resolved = resolveHost(host, timeoutMs);
        if (!resolved.ok) {
            pinned.reason = resolved.error.empty() ? "host did not resolve" : resolved.error;
            return pinned;
        }
        for (const auto& address : resolved.addresses) {
            if (!allowlist.containsAddress(address)) {
                pinned.reason = "address " + address + " is outside the allowlist " + allowlist.describe();
                return pinned;
            }
        }
        pinned.allowed = true;
        pinned.address = resolved.addresses.front();
        return pinned;
    }

    bool constantTimeEquals(std::string_view left, std::string_view right) {
        if (left.size() != right.size()) {
            return false;
        }
        unsigned char diff = 0;
        for (size_t i = 0; i < left.size(); ++i) {
            diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(left[i]) ^ static_cast<unsigned char>(right[i])));
        }
        return diff == 0;
    }

} // namespace NMC::Server::NetSecurity
