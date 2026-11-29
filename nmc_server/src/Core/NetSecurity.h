// NetSecurity.h
// Network trust helpers shared by outbound callers: CIDR allowlists, DNS
// resolution with a deadline, and resolved-address pinning.
//
// Why this exists: Continuum attaches credentials (the Tracey status bearer,
// central-auth lookups) to outbound requests. A destination host name that is
// checked once and then re-resolved by the HTTP client can be rebound to a
// different address between the check and the connect. The helpers here
// resolve once, check every resolved address against an explicit allowlist,
// and hand back one address to pin the connection to (cpp-httplib's
// set_hostname_addr_map keeps the Host header and TLS SNI on the original
// name while connecting to the pinned address).
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace NMC::Server::NetSecurity {

    /// One parsed CIDR block. IPv4 blocks are stored as IPv4-mapped IPv6
    /// (::ffff:a.b.c.d/96+n) so that a single comparison path covers both
    /// families and IPv4-mapped IPv6 peers match their IPv4 block.
    struct CidrBlock {
        std::array<uint8_t, 16> network{};
        int prefixBits{0};
        std::string text;
    };

    /// An ordered set of CIDR blocks. An empty allowlist matches nothing
    /// (fail closed): callers that need "allow all" must say so explicitly
    /// with 0.0.0.0/0 and ::/0.
    class CidrAllowlist {
    public:
        /// Parses a comma, semicolon or whitespace separated list such as
        /// "127.0.0.0/8, ::1/128 192.168.1.0/24". A bare address is treated as
        /// a host route (/32 or /128). Returns false and sets @p error on the
        /// first malformed entry; entries parsed before the error are kept.
        bool parse(std::string_view spec, std::string& error);

        /// True when @p ipLiteral (IPv4 or IPv6 text, no brackets) falls
        /// inside any block. Non-literals never match.
        bool containsAddress(std::string_view ipLiteral) const;

        bool empty() const { return blocks_.empty(); }
        size_t size() const { return blocks_.size(); }
        /// Comma-joined canonical text of the parsed blocks, for status output.
        std::string describe() const;

    private:
        std::vector<CidrBlock> blocks_;
    };

    /// Result of resolving a host name with a deadline.
    struct ResolveResult {
        bool ok{false};
        bool timedOut{false};
        std::vector<std::string> addresses; ///< numeric IPv4/IPv6 text, de-duplicated, resolver order
        std::string error;
    };

    /// Resolves @p host with getaddrinfo on a helper thread and waits at most
    /// @p timeoutMs. getaddrinfo itself cannot be cancelled; on timeout the
    /// helper thread finishes in the background and its result is discarded,
    /// so the caller is never blocked beyond the deadline. IP literals are
    /// returned immediately without a lookup.
    ResolveResult resolveHost(const std::string& host, int timeoutMs);

    /// Outcome of pinning a destination host to an allowlisted address.
    struct PinnedAddress {
        bool allowed{false};
        std::string address; ///< numeric address to connect to when allowed
        std::string reason;  ///< why the destination was refused
    };

    /// Resolves @p host (with @p timeoutMs) and allows it only when every
    /// resolved address is inside @p allowlist, so a name that answers with a
    /// mix of internal and external addresses is refused. Returns the first
    /// resolved address for the caller to pin the connection to.
    PinnedAddress pinToAllowlist(const std::string& host, const CidrAllowlist& allowlist, int timeoutMs);

    /// True for an IPv4 or IPv6 literal (no brackets).
    bool isIpLiteral(std::string_view value);

    /// Constant-time comparison of two byte strings. Leaks only whether the
    /// lengths differ.
    bool constantTimeEquals(std::string_view left, std::string_view right);

} // namespace NMC::Server::NetSecurity
