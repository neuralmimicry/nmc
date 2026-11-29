// Unit tests for Tracey discovery signature verification (NMC-G02) and the
// CIDR allowlist / address pinning used before Continuum attaches its Tracey
// status bearer token.
//
// The CURRENT and LEGACY datagrams below were produced by a Rust program that
// serialises an AgentAnnouncement with serde_json and signs it with the
// blake3 crate (1.8.3) using the exact format strings of sign_payload and
// sign_payload_legacy in tracey/src/discovery.rs, with the shared key
// "nmc-g02-fixture-key". They pin cross-implementation compatibility: a
// change on either side that breaks verification fails this test.

#include "../../nmc_server/src/Core/NetSecurity.h"
#include "../../nmc_server/src/Core/TraceyDiscoveryAuth.h"

#include <iostream>
#include <string>

namespace {

    int failures = 0;

    void check(bool condition, const std::string& name) {
        if (condition) {
            std::cout << "ok   " << name << "\n";
        } else {
            std::cout << "FAIL " << name << "\n";
            ++failures;
        }
    }

    std::string replaceOnce(std::string text, const std::string& from, const std::string& to) {
        const auto pos = text.find(from);
        if (pos == std::string::npos) {
            std::cerr << "fixture edit not applied: " << from << "\n";
            ++failures;
            return text;
        }
        text.replace(pos, from.size(), to);
        return text;
    }

    const std::string kFixtureKey = "nmc-g02-fixture-key";

    const std::string kCurrent =
            R"({"agent_id":"tracey-qc01","agent_version":"0.9.4","ts_ms":1796000000123,"addr":"192.168.1.21:47990",)"
            R"("status_addr":"http://192.168.1.21:48000","ban_advertisement":{"ts_ms":1796000000000,"epoch":7,"entries":)"
            R"([{"ip":"203.0.113.9","jail":"sshd","expires_ms":null,"ban_count":3,"last_ban_ms":1795999990000}]},)"
            R"("fault_advertisement":{"ts_ms":1796000000000,"epoch":2,"entries":[{"key":"gpu0:ecc","gpu_id":"gpu0",)"
            R"("probe_type":"ecc","state":"active","severity":"high","risk":0.8125,"confidence":0.1,"count":4,)"
            R"("first_seen_ms":1795999000000,"last_seen_ms":1796000000000}]},"slurm":null,"capabilities":{"os":"linux",)"
            R"("arch":"aarch64","cpu_cores":8,"tags":["rk1","gpu"]},)"
            R"("signature":"7ee9a37bc65318d48d13673756071765a30836fba98fb9a350000818cd823017","is_coordinator":true,)"
            R"("coordinator_epoch":12,"score":4711,"prometheus_probe":{"ready":true,"latency_ms":3,"bandwidth_mbps":941.25,)"
            R"("sampled_at_ms":1796000000001}})";

    const std::string kLegacy =
            R"({"agent_id":"tracey-qc01","agent_version":null,"ts_ms":1796000000123,"addr":"192.168.1.21:47990",)"
            R"("status_addr":"http://192.168.1.21:48000","ban_advertisement":null,"fault_advertisement":null,"slurm":null,)"
            R"("capabilities":{"os":"linux","arch":"aarch64","cpu_cores":8,"tags":["rk1","gpu"]},)"
            R"("signature":"de9be7d0d15c1d06ee716300ce41fd9c9e3a967e01839c18cfa6d58551726261","is_coordinator":true,)"
            R"("coordinator_epoch":12,"score":4711,"prometheus_probe":null})";

    bool verifies(const std::string& datagram, const NMC::Server::TraceyDiscovery::Keyring& keyring) {
        NMC::Server::TraceyDiscovery::Announcement announcement;
        std::string reason;
        if (!NMC::Server::TraceyDiscovery::parseAnnouncement(datagram, announcement, reason)) {
            return false;
        }
        return NMC::Server::TraceyDiscovery::verifySignature(announcement, keyring);
    }

    void testBlake3KnownAnswers() {
        using namespace NMC::Server::TraceyDiscovery;
        // Official BLAKE3 test vector for "abc".
        check(blake3Hex("abc") == "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85",
              "BLAKE3(\"abc\") matches the reference vector");
        // Keyed hash of the empty input under derive_key(fixture), from the blake3 crate.
        check(keyedBlake3Hex(deriveKey(kFixtureKey), "") ==
                      "1087ca56225a45f661ac1c61e40b6ec072f15f45a85a42d5b1f959b4c02367f8",
              "keyed BLAKE3 with Tracey's key derivation matches the Rust crate");
    }

    void testValidAnnouncements() {
        using namespace NMC::Server::TraceyDiscovery;
        Keyring keyring;
        keyring.addSharedKeys(kFixtureKey);
        check(verifies(kCurrent, keyring), "current-format announcement signed by Tracey verifies");
        check(verifies(kLegacy, keyring), "legacy-format announcement signed by Tracey verifies");

        Keyring rotating;
        check(rotating.addSharedKeys("old-fleet-key, " + kFixtureKey) == 2, "keyring accepts a rotation list");
        check(verifies(kCurrent, rotating), "announcement verifies when its key is one of several trusted keys");

        Keyring published;
        published.addSharedKeys("tracey-dev-key-change-me");
        check(published.empty() && published.refusedPublicKeys() == 1,
              "the public development key is never trusted");

        Announcement parsed;
        std::string reason;
        check(parseAnnouncement(kCurrent, parsed, reason), "current announcement parses");
        const auto signedView = parsed.toSignedJson();
        check(signedView.value("status_addr", "") == "http://192.168.1.21:48000", "signed view keeps status_addr");
        check(!signedView.contains("slurm") && !signedView.contains("signature"), "signed view drops unsigned fields");
    }

    void testForgedAnnouncementsAreRefused() {
        using namespace NMC::Server::TraceyDiscovery;
        Keyring keyring;
        keyring.addSharedKeys(kFixtureKey);

        Keyring wrongKey;
        wrongKey.addSharedKeys("attacker-guess");
        check(!verifies(kCurrent, wrongKey), "announcement signed with another key is refused");
        check(!verifies(kCurrent, Keyring{}), "empty keyring verifies nothing");

        check(!verifies(replaceOnce(kCurrent, "http://192.168.1.21:48000", "http://192.168.1.66:48000"), keyring),
              "redirected status_addr breaks the signature");
        check(!verifies(replaceOnce(kCurrent, R"("ban_count":3)", R"("ban_count":4)"), keyring),
              "tampered ban_advertisement breaks the signature");
        check(!verifies(replaceOnce(kCurrent, R"("bandwidth_mbps":941.25)", R"("bandwidth_mbps":941.5)"), keyring),
              "tampered prometheus_probe breaks the signature");
        check(!verifies(replaceOnce(kCurrent, R"("ts_ms":1796000000123)", R"("ts_ms":1796000099123)"), keyring),
              "replayed announcement with a refreshed timestamp breaks the signature");
        check(!verifies(replaceOnce(kCurrent, R"("is_coordinator":true)", R"("is_coordinator":false)"), keyring),
              "flipped coordinator flag breaks the signature");
        check(!verifies(replaceOnce(kCurrent, R"("ban_advertisement":{"ts_ms")", R"("ban_advertisement":{ "ts_ms")"), keyring),
              "re-formatted nested object fails closed");
        check(!verifies(replaceOnce(kCurrent, R"("agent_version":"0.9.4")", R"("agent_version":null)"), keyring),
              "downgrade to the legacy format breaks the signature");

        const std::string unsignedDatagram = replaceOnce(
                kCurrent, R"("signature":"7ee9a37bc65318d48d13673756071765a30836fba98fb9a350000818cd823017")",
                R"("signature":"present-but-not-a-mac")");
        check(!verifies(unsignedDatagram, keyring), "presence of a signature string is not enough");

        Announcement parsed;
        std::string reason;
        const std::string noSignature = replaceOnce(
                kLegacy, R"("signature":"de9be7d0d15c1d06ee716300ce41fd9c9e3a967e01839c18cfa6d58551726261",)", "");
        check(!parseAnnouncement(noSignature, parsed, reason), "announcement without a signature is rejected");

        // Duplicate keys let a JSON parser see a different value than the one
        // that was signed; serde rejects them and so must we.
        const std::string duplicate = replaceOnce(kCurrent, R"("slurm":null,)",
                                                  R"("status_addr":"http://10.9.9.9:48000","slurm":null,)");
        check(!parseAnnouncement(duplicate, parsed, reason), "duplicate top-level keys are rejected");

        // An alias appended to a captured, valid announcement must not leak
        // into what Continuum stores.
        const std::string withAlias = replaceOnce(kCurrent, R"("slurm":null,)",
                                                  R"("statusAddr":"http://10.9.9.9:48000","slurm":null,)");
        check(verifies(withAlias, keyring), "unsigned alias keys do not affect the signed fields");
        check(parseAnnouncement(withAlias, parsed, reason) && !parsed.toSignedJson().contains("statusAddr") &&
                      parsed.statusAddr == "http://192.168.1.21:48000",
              "unsigned alias keys are dropped from the signed view");

        check(!parseAnnouncement(R"({"agent_id":"x","ts_ms":-5,"capabilities":{},"signature":""})", parsed, reason),
              "negative timestamps are rejected");
        check(!parseAnnouncement(kCurrent + "garbage", parsed, reason), "trailing data is rejected");
        check(!parseAnnouncement("[]", parsed, reason), "non-object datagrams are rejected");
    }

    void testCidrAllowlist() {
        using namespace NMC::Server::NetSecurity;
        CidrAllowlist list;
        std::string error;
        check(list.parse("127.0.0.0/8, ::1/128 192.168.1.0/24;10.0.0.5", error) && list.size() == 4,
              "allowlist parses mixed separators and a bare host");
        check(list.containsAddress("127.0.0.1") && list.containsAddress("192.168.1.200") &&
                      list.containsAddress("::1") && list.containsAddress("10.0.0.5"),
              "allowlisted addresses match");
        check(list.containsAddress("::ffff:192.168.1.7"), "IPv4-mapped IPv6 matches its IPv4 block");
        check(!list.containsAddress("192.168.2.1") && !list.containsAddress("10.0.0.6") &&
                      !list.containsAddress("8.8.8.8") && !list.containsAddress("fe80::1"),
              "addresses outside the allowlist do not match");
        check(!list.containsAddress("localhost"), "host names never match without resolution");

        CidrAllowlist bad;
        check(!bad.parse("10.0.0.0/33", error), "IPv4 prefix above 32 is rejected");
        check(!bad.parse("300.1.1.1/8", error), "invalid IPv4 address is rejected");
        check(!bad.parse("not-an-ip", error), "non-address entry is rejected");

        CidrAllowlist empty;
        check(!empty.containsAddress("127.0.0.1"), "empty allowlist matches nothing");

        CidrAllowlist loopback;
        loopback.parse("127.0.0.0/8,::1/128", error);
        const auto pinnedLiteral = pinToAllowlist("127.0.0.1", loopback, 500);
        check(pinnedLiteral.allowed && pinnedLiteral.address == "127.0.0.1", "loopback literal is pinned");
        const auto refused = pinToAllowlist("192.168.1.21", loopback, 500);
        check(!refused.allowed, "private address outside the bearer allowlist is refused");
        const auto refusedEmpty = pinToAllowlist("127.0.0.1", empty, 500);
        check(!refusedEmpty.allowed, "an empty allowlist refuses every destination");
        const auto resolved = pinToAllowlist("localhost", loopback, 2000);
        check(resolved.allowed && loopback.containsAddress(resolved.address),
              "a name is pinned to an allowlisted resolved address");
        CidrAllowlist v4Only;
        v4Only.parse("192.168.0.0/16", error);
        check(!pinToAllowlist("localhost", v4Only, 2000).allowed,
              "a name resolving outside the allowlist is refused");

        check(constantTimeEquals("abc", "abc") && !constantTimeEquals("abc", "abd") && !constantTimeEquals("abc", "ab"),
              "constant-time comparison");
    }

} // namespace

int main() {
    testBlake3KnownAnswers();
    testValidAnnouncements();
    testForgedAnnouncementsAreRefused();
    testCidrAllowlist();
    if (failures > 0) {
        std::cerr << failures << " Tracey discovery auth check(s) failed\n";
        return 1;
    }
    std::cout << "Tracey discovery auth checks passed\n";
    return 0;
}
