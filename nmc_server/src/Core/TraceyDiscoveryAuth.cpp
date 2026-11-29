// TraceyDiscoveryAuth.cpp
// See TraceyDiscoveryAuth.h for the wire format and trust model.

#include "TraceyDiscoveryAuth.h"
#include "NetSecurity.h"

#include <blake3.h>

#include <cctype>
#include <fstream>
#include <map>
#include <sstream>

namespace NMC::Server::TraceyDiscovery {

    namespace {

        // Limits mirror tracey/src/discovery.rs so Continuum accepts exactly
        // what a Tracey peer would accept.
        constexpr size_t kMaxAgentIdLen = 128;
        constexpr size_t kMaxAddrLen = 256;
        constexpr size_t kMaxVersionLen = 64;
        constexpr size_t kMaxTags = 64;
        constexpr size_t kMaxTagLen = 64;

        std::string toHex(const uint8_t* bytes, size_t size) {
            static constexpr char kDigits[] = "0123456789abcdef";
            std::string out;
            out.reserve(size * 2);
            for (size_t i = 0; i < size; ++i) {
                out.push_back(kDigits[bytes[i] >> 4]);
                out.push_back(kDigits[bytes[i] & 0x0F]);
            }
            return out;
        }

        std::string trimAscii(std::string_view value) {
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

        /// Minimal structural scanner that records the raw byte span of each
        /// top-level value in a JSON object. Value semantics come from
        /// nlohmann::json; this only locates bytes, so it accepts any input
        /// nlohmann accepted and rejects duplicate keys (serde does too).
        class TopLevelSpans {
        public:
            explicit TopLevelSpans(std::string_view text) : text_(text) {}

            bool scan(std::map<std::string, std::string_view>& spans, std::string& reason) {
                skipWs();
                if (!consume('{')) {
                    reason = "announcement is not a JSON object";
                    return false;
                }
                skipWs();
                if (consume('}')) {
                    return trailingOnly(reason);
                }
                while (true) {
                    skipWs();
                    const size_t keyStart = pos_;
                    if (!skipString()) {
                        reason = "malformed object key";
                        return false;
                    }
                    const auto decodedKey = nlohmann::json::parse(text_.substr(keyStart, pos_ - keyStart), nullptr, false);
                    if (!decodedKey.is_string()) {
                        reason = "malformed object key";
                        return false;
                    }
                    skipWs();
                    if (!consume(':')) {
                        reason = "missing ':' after key";
                        return false;
                    }
                    skipWs();
                    const size_t valueStart = pos_;
                    if (!skipValue()) {
                        reason = "malformed value";
                        return false;
                    }
                    const std::string key = decodedKey.get<std::string>();
                    if (!spans.emplace(key, text_.substr(valueStart, pos_ - valueStart)).second) {
                        reason = "duplicate key '" + key + "'";
                        return false;
                    }
                    skipWs();
                    if (consume(',')) {
                        continue;
                    }
                    if (consume('}')) {
                        return trailingOnly(reason);
                    }
                    reason = "expected ',' or '}'";
                    return false;
                }
            }

        private:
            bool trailingOnly(std::string& reason) {
                skipWs();
                if (pos_ != text_.size()) {
                    reason = "trailing data after announcement object";
                    return false;
                }
                return true;
            }

            void skipWs() {
                while (pos_ < text_.size() &&
                       (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\n' || text_[pos_] == '\r')) {
                    ++pos_;
                }
            }

            bool consume(char expected) {
                if (pos_ < text_.size() && text_[pos_] == expected) {
                    ++pos_;
                    return true;
                }
                return false;
            }

            bool skipString() {
                if (!consume('"')) {
                    return false;
                }
                while (pos_ < text_.size()) {
                    const char ch = text_[pos_++];
                    if (ch == '\\') {
                        if (pos_ >= text_.size()) {
                            return false;
                        }
                        ++pos_;
                    } else if (ch == '"') {
                        return true;
                    }
                }
                return false;
            }

            bool skipValue() {
                if (pos_ >= text_.size()) {
                    return false;
                }
                const char first = text_[pos_];
                if (first == '"') {
                    return skipString();
                }
                if (first == '{' || first == '[') {
                    int depth = 0;
                    while (pos_ < text_.size()) {
                        const char ch = text_[pos_];
                        if (ch == '"') {
                            if (!skipString()) {
                                return false;
                            }
                            continue;
                        }
                        ++pos_;
                        if (ch == '{' || ch == '[') {
                            ++depth;
                        } else if (ch == '}' || ch == ']') {
                            if (--depth == 0) {
                                return true;
                            }
                        }
                    }
                    return false;
                }
                const size_t start = pos_;
                while (pos_ < text_.size()) {
                    const char ch = text_[pos_];
                    if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
                        break;
                    }
                    ++pos_;
                }
                return pos_ > start;
            }

            std::string_view text_;
            size_t pos_{0};
        };

        bool optionalString(const nlohmann::json& object, const char* key, std::string& out, std::string& reason) {
            out.clear();
            const auto it = object.find(key);
            if (it == object.end() || it->is_null()) {
                return true;
            }
            if (!it->is_string()) {
                reason = std::string(key) + " must be a string or null";
                return false;
            }
            out = it->get<std::string>();
            return true;
        }

        bool optionalUnsigned(const nlohmann::json& object, const char* key, std::optional<uint64_t>& out, std::string& reason) {
            out.reset();
            const auto it = object.find(key);
            if (it == object.end() || it->is_null()) {
                return true;
            }
            if (!it->is_number_unsigned()) {
                reason = std::string(key) + " must be an unsigned integer or null";
                return false;
            }
            out = it->get<uint64_t>();
            return true;
        }

        std::string digestOf(const std::map<std::string, std::string_view>& spans, const char* key) {
            const auto it = spans.find(key);
            if (it == spans.end() || it->second == "null") {
                return "";
            }
            return blake3Hex(it->second);
        }

    } // namespace

    Key deriveKey(std::string_view sharedKey) {
        Key key{};
        blake3_hasher hasher;
        blake3_hasher_init(&hasher);
        blake3_hasher_update(&hasher, sharedKey.data(), sharedKey.size());
        blake3_hasher_finalize(&hasher, key.data(), key.size());
        return key;
    }

    std::string blake3Hex(std::string_view data) {
        uint8_t out[BLAKE3_OUT_LEN];
        blake3_hasher hasher;
        blake3_hasher_init(&hasher);
        blake3_hasher_update(&hasher, data.data(), data.size());
        blake3_hasher_finalize(&hasher, out, sizeof(out));
        return toHex(out, sizeof(out));
    }

    std::string keyedBlake3Hex(const Key& key, std::string_view data) {
        uint8_t out[BLAKE3_OUT_LEN];
        blake3_hasher hasher;
        blake3_hasher_init_keyed(&hasher, key.data());
        blake3_hasher_update(&hasher, data.data(), data.size());
        blake3_hasher_finalize(&hasher, out, sizeof(out));
        return toHex(out, sizeof(out));
    }

    void Keyring::addSharedKey(std::string_view sharedKey) {
        // Published in deploy.sh / ansible/deploy.yml as a placeholder.
        static constexpr std::string_view kPublicDevelopmentKey = "tracey-dev-key-change-me";
        if (sharedKey == kPublicDevelopmentKey) {
            ++refusedPublicKeys_;
            return;
        }
        const Key key = deriveKey(sharedKey);
        for (const auto& existing : keys_) {
            if (existing == key) {
                return;
            }
        }
        keys_.push_back(key);
    }

    size_t Keyring::addSharedKeys(std::string_view list) {
        const size_t before = keys_.size();
        std::string token;
        auto flush = [&]() {
            const std::string trimmed = trimAscii(token);
            token.clear();
            if (!trimmed.empty()) {
                addSharedKey(trimmed);
            }
        };
        for (const char ch : list) {
            if (ch == ',' || ch == ';' || ch == '\n' || ch == '\r') {
                flush();
            } else {
                token.push_back(ch);
            }
        }
        flush();
        return keys_.size() - before;
    }

    bool Keyring::addKeyFile(const std::string& path, std::string& error) {
        error.clear();
        std::ifstream input(path);
        if (!input) {
            error = "cannot read discovery key file '" + path + "'";
            return false;
        }
        std::string line;
        while (std::getline(input, line)) {
            const std::string trimmed = trimAscii(line);
            if (trimmed.empty() || trimmed.front() == '#') {
                continue;
            }
            addSharedKey(trimmed);
        }
        return true;
    }

    nlohmann::json Announcement::toSignedJson() const {
        nlohmann::json out = {
                {"agent_id", agentId},
                {"ts_ms", tsMs},
                {"addr", addr},
                {"status_addr", statusAddr},
                {"capabilities", {
                        {"os", os},
                        {"arch", arch},
                        {"cpu_cores", cpuCores},
                        {"tags", tags}
                }}
        };
        if (agentVersion.has_value()) {
            out["agent_version"] = *agentVersion;
        }
        if (isCoordinator.has_value()) {
            out["is_coordinator"] = *isCoordinator;
        }
        if (coordinatorEpoch.has_value()) {
            out["coordinator_epoch"] = *coordinatorEpoch;
        }
        if (score.has_value()) {
            out["score"] = *score;
        }
        return out;
    }

    bool parseAnnouncement(std::string_view datagram, Announcement& out, std::string& reason) {
        out = Announcement{};
        reason.clear();

        const auto payload = nlohmann::json::parse(datagram.begin(), datagram.end(), nullptr, false);
        if (payload.is_discarded() || !payload.is_object()) {
            reason = "announcement is not a JSON object";
            return false;
        }
        std::map<std::string, std::string_view> spans;
        TopLevelSpans scanner(datagram);
        if (!scanner.scan(spans, reason)) {
            return false;
        }

        const auto agentIdIt = payload.find("agent_id");
        if (agentIdIt == payload.end() || !agentIdIt->is_string()) {
            reason = "agent_id must be a string";
            return false;
        }
        out.agentId = agentIdIt->get<std::string>();
        if (trimAscii(out.agentId).empty() || out.agentId.size() > kMaxAgentIdLen) {
            reason = "agent_id is empty or too long";
            return false;
        }

        std::string version;
        if (!optionalString(payload, "agent_version", version, reason)) {
            return false;
        }
        if (payload.contains("agent_version") && payload["agent_version"].is_string()) {
            if (version.size() > kMaxVersionLen) {
                reason = "agent_version is too long";
                return false;
            }
            out.agentVersion = version;
        }

        const auto tsIt = payload.find("ts_ms");
        if (tsIt == payload.end() || !tsIt->is_number_unsigned()) {
            reason = "ts_ms must be an unsigned integer";
            return false;
        }
        out.tsMs = tsIt->get<uint64_t>();

        if (!optionalString(payload, "addr", out.addr, reason) ||
            !optionalString(payload, "status_addr", out.statusAddr, reason)) {
            return false;
        }
        if (out.addr.size() > kMaxAddrLen || out.statusAddr.size() > kMaxAddrLen) {
            reason = "addr or status_addr is too long";
            return false;
        }

        const auto capsIt = payload.find("capabilities");
        if (capsIt == payload.end() || !capsIt->is_object()) {
            reason = "capabilities must be an object";
            return false;
        }
        const auto& caps = *capsIt;
        if (!caps.contains("os") || !caps["os"].is_string() || !caps.contains("arch") || !caps["arch"].is_string()) {
            reason = "capabilities.os and capabilities.arch must be strings";
            return false;
        }
        if (!caps.contains("cpu_cores") || !caps["cpu_cores"].is_number_unsigned()) {
            reason = "capabilities.cpu_cores must be an unsigned integer";
            return false;
        }
        if (!caps.contains("tags") || !caps["tags"].is_array()) {
            reason = "capabilities.tags must be an array";
            return false;
        }
        out.os = caps["os"].get<std::string>();
        out.arch = caps["arch"].get<std::string>();
        out.cpuCores = caps["cpu_cores"].get<uint64_t>();
        if (caps["tags"].size() > kMaxTags) {
            reason = "too many capability tags";
            return false;
        }
        for (const auto& tag : caps["tags"]) {
            if (!tag.is_string() || tag.get_ref<const std::string&>().size() > kMaxTagLen) {
                reason = "capability tags must be short strings";
                return false;
            }
            out.tags.push_back(tag.get<std::string>());
        }

        const auto signatureIt = payload.find("signature");
        if (signatureIt == payload.end() || !signatureIt->is_string()) {
            reason = "signature must be a string";
            return false;
        }
        out.signature = signatureIt->get<std::string>();

        if (payload.contains("is_coordinator") && !payload["is_coordinator"].is_null()) {
            if (!payload["is_coordinator"].is_boolean()) {
                reason = "is_coordinator must be a boolean or null";
                return false;
            }
            out.isCoordinator = payload["is_coordinator"].get<bool>();
        }
        if (!optionalUnsigned(payload, "coordinator_epoch", out.coordinatorEpoch, reason) ||
            !optionalUnsigned(payload, "score", out.score, reason)) {
            return false;
        }

        out.banDigest = digestOf(spans, "ban_advertisement");
        out.faultDigest = digestOf(spans, "fault_advertisement");
        out.probeDigest = digestOf(spans, "prometheus_probe");
        return true;
    }

    std::string canonicalSigningInput(const Announcement& a) {
        std::string tags;
        for (size_t i = 0; i < a.tags.size(); ++i) {
            if (i > 0) {
                tags += ",";
            }
            tags += a.tags[i];
        }
        std::ostringstream out;
        out << a.agentId << '|';
        const bool currentFormat = a.agentVersion.has_value() && !trimAscii(*a.agentVersion).empty();
        if (currentFormat) {
            out << *a.agentVersion << '|';
        }
        out << a.tsMs << '|'
            << a.addr << '|'
            << a.statusAddr << '|'
            << a.os << '|'
            << a.arch << '|'
            << a.cpuCores << '|'
            << tags << '|'
            << (a.isCoordinator.value_or(false) ? "true" : "false") << '|'
            << a.coordinatorEpoch.value_or(0) << '|'
            << a.score.value_or(0) << '|'
            << a.banDigest << '|'
            << a.faultDigest << '|'
            << a.probeDigest;
        return out.str();
    }

    std::string sign(const Announcement& a, const Key& key) {
        return keyedBlake3Hex(key, canonicalSigningInput(a));
    }

    bool verifySignature(const Announcement& a, const Keyring& keyring) {
        if (keyring.empty() || a.signature.size() != BLAKE3_OUT_LEN * 2) {
            return false;
        }
        const std::string input = canonicalSigningInput(a);
        bool matched = false;
        // Check every key (no early exit) so timing does not reveal which
        // configured key, if any, matched.
        for (const auto& key : keyring.keys()) {
            matched = NetSecurity::constantTimeEquals(keyedBlake3Hex(key, input), a.signature) || matched;
        }
        return matched;
    }

} // namespace NMC::Server::TraceyDiscovery
