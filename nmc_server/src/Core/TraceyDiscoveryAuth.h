// TraceyDiscoveryAuth.h
// Cryptographic verification of Tracey UDP discovery announcements.
//
// Tracey (tracey/src/discovery.rs) signs every gossip announcement with a
// keyed BLAKE3 MAC:
//
//   key       = BLAKE3(shared_key)                      (32 bytes)
//   signature = hex(BLAKE3_keyed(key, canonical_input))
//
// where canonical_input is the '|'-joined field list produced by
// `sign_payload` (announcements that carry agent_version) or
// `sign_payload_legacy` (older agents without it):
//
//   agent_id | agent_version | ts_ms | addr | status_addr | os | arch |
//   cpu_cores | tags(joined by ',') | is_coordinator | coordinator_epoch |
//   score | ban_digest | fault_digest | probe_digest
//
// The three digests are hex(BLAKE3(serde_json bytes)) of the nested
// ban_advertisement, fault_advertisement and prometheus_probe objects, or an
// empty string when the field is null or absent. Tracey serialises the whole
// announcement with serde_json, so the byte span of each nested value inside
// the datagram is exactly the serialisation the sender hashed. This module
// therefore hashes the raw spans rather than re-serialising parsed JSON
// (which would not reproduce serde's key order or number formatting).
//
// Only the fields covered by the signature are returned to the caller; any
// other keys in the datagram (aliases such as statusAddr, slurm snapshots,
// extra capability keys) are dropped so an attacker cannot append unsigned
// data to a captured, validly signed announcement.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace NMC::Server::TraceyDiscovery {

    using Key = std::array<uint8_t, 32>;

    /// BLAKE3(sharedKey): the key derivation Tracey's derive_key performs.
    Key deriveKey(std::string_view sharedKey);
    /// Lower-case hex BLAKE3 hash of @p data.
    std::string blake3Hex(std::string_view data);
    /// Lower-case hex keyed BLAKE3 MAC of @p data.
    std::string keyedBlake3Hex(const Key& key, std::string_view data);

    /// Set of trusted discovery keys. Several keys may be configured at once
    /// so the fleet key can be rotated without a flag day.
    class Keyring {
    public:
        /// Adds every key in a comma, semicolon or newline separated list.
        /// Surrounding whitespace is trimmed; empty entries are ignored.
        /// Returns the number of keys added.
        size_t addSharedKeys(std::string_view list);
        /// Adds one key per non-empty line of @p path; lines starting with
        /// '#' are comments. Returns false (and sets @p error) when the file
        /// cannot be read.
        bool addKeyFile(const std::string& path, std::string& error);
        /// Adds a single key verbatim (no list splitting). The development
        /// default published in the deploy scripts is refused, because anyone
        /// can sign with a key that is in the source tree.
        void addSharedKey(std::string_view sharedKey);

        /// Keys refused because they are publicly known development defaults.
        size_t refusedPublicKeys() const { return refusedPublicKeys_; }
        bool empty() const { return keys_.empty(); }
        size_t size() const { return keys_.size(); }
        const std::vector<Key>& keys() const { return keys_; }

    private:
        std::vector<Key> keys_;
        size_t refusedPublicKeys_{0};
    };

    /// The signed fields of one announcement, as parsed from the datagram.
    struct Announcement {
        std::string agentId;
        std::optional<std::string> agentVersion;
        uint64_t tsMs{0};
        std::string addr;       ///< "" when null/absent
        std::string statusAddr; ///< "" when null/absent
        std::string os;
        std::string arch;
        uint64_t cpuCores{0};
        std::vector<std::string> tags;
        std::optional<bool> isCoordinator;
        std::optional<uint64_t> coordinatorEpoch;
        std::optional<uint64_t> score;
        std::string banDigest;
        std::string faultDigest;
        std::string probeDigest;
        std::string signature;

        /// JSON view restricted to the signed fields, using the canonical key
        /// names (agent_id, ts_ms, addr, status_addr, capabilities{os, arch,
        /// cpu_cores, tags}, is_coordinator, coordinator_epoch, score).
        nlohmann::json toSignedJson() const;
    };

    /// Parses a raw datagram with the same structural rules serde applies
    /// to Tracey's AgentAnnouncement: a single JSON object, no duplicate
    /// top-level keys, required fields with the right types. Returns false
    /// with a short @p reason on any violation.
    bool parseAnnouncement(std::string_view datagram, Announcement& out, std::string& reason);

    /// The exact byte string Tracey feeds to the keyed hash for @p a.
    std::string canonicalSigningInput(const Announcement& a);

    /// True when @p a carries a signature produced by any key in @p keyring.
    /// Comparison is constant time per key.
    bool verifySignature(const Announcement& a, const Keyring& keyring);

    /// Produces a signature for @p a with @p key (used by tests and by
    /// tooling that needs to emit Tracey-compatible announcements).
    std::string sign(const Announcement& a, const Key& key);

} // namespace NMC::Server::TraceyDiscovery
