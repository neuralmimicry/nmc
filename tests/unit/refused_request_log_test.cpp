// Unit tests for RefusedRequestLog, the log line for a request that was
// refused because the caller's service_access level is too low, and for
// onOneLine, which keeps text from a request on one log line.

#include "../../nmc_server/src/Core/LogText.h"
#include "../../nmc_server/src/Core/RefusedRequestLog.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <iostream>
#include <string>

namespace {
    using NMC::Server::RefusedRequest;
    using NMC::Server::RefusedRequestLog;

    int failures = 0;

    void check(bool condition, const std::string& name) {
        std::cout << (condition ? "ok   " : "FAIL ") << name << "\n";
        if (!condition) {
            ++failures;
        }
    }

    RefusedRequest refusal(const std::string& account = "reader") {
        return {account, "DELETE", R"(/ssh/delete/([^/]+))", "continuum", "control", "observe"};
    }

    // The fields of a line; a line that does not start as expected or is not
    // JSON after that gives a null value.
    nlohmann::json fieldsOf(const std::string& line) {
        const std::string prefix = "[WARN] authz refused: ";
        if (line.rfind(prefix, 0) != 0) {
            return nullptr;
        }
        return nlohmann::json::parse(line.substr(prefix.size()), nullptr, false);
    }

    bool onlyPrintableAscii(const std::string& line) {
        for (const char c : line) {
            if (c < ' ' || c > '~') {
                return false;
            }
        }
        return true;
    }
} // namespace

int main() {
    const auto start = std::chrono::steady_clock::now();
    const auto interval = RefusedRequestLog::repeatAfter;

    {
        RefusedRequestLog log;
        const auto line = log.lineFor(refusal(), start);
        check(line.has_value(), "a refusal gives a line");
        check(line.value_or("") ==
              R"x([WARN] authz refused: {"account":"reader","method":"DELETE","route":"/ssh/delete/([^/]+)",)x"
              R"("required":"continuum:control","held":"continuum:observe"})",
              "the line has the account, method, route and both levels: " + line.value_or(""));

        check(!log.lineFor(refusal(), start).has_value(), "the same refusal gives no second line");
        check(!log.lineFor(refusal(), start + interval - std::chrono::seconds(1)).has_value(),
              "it gives none until the time is over");
        const auto next = log.lineFor(refusal(), start + interval);
        check(next.has_value() && fieldsOf(*next).value("left_out", 0) == 2,
              "the next line says how many were left out: " + next.value_or(""));
        const auto later = log.lineFor(refusal(), start + 2 * interval);
        check(later.has_value() && !fieldsOf(*later).contains("left_out"),
              "the count starts again after each line: " + later.value_or(""));
    }
    {
        RefusedRequestLog log;
        log.lineFor(refusal(), start);
        check(log.lineFor(refusal("writer"), start).has_value(), "another account gives its own line");
        RefusedRequest other = refusal();
        other.method = "POST";
        check(log.lineFor(other, start).has_value(), "another method gives its own line");
        other = refusal();
        other.route = "/model/upload";
        check(log.lineFor(other, start).has_value(), "another route gives its own line");
        other = refusal();
        other.heldLevel = "use";
        check(log.lineFor(other, start).has_value(), "a changed level gives a line at once");
        other = refusal();
        other.route = "";
        const auto unlisted = log.lineFor(other, start);
        check(unlisted.has_value() && fieldsOf(*unlisted).value("route", "") == "(no rule)",
              "a route without a rule is named as such: " + unlisted.value_or(""));
    }
    {
        RefusedRequestLog log;
        const std::string name = "eve\n[WARN] authz refused: {\"account\":\"reader\"}\r\n\x1b[2K\x7f\xe2\x80\xa8" "end";
        const auto line = log.lineFor(refusal(name), start);
        check(line.has_value() && onlyPrintableAscii(*line),
              "line breaks and control characters in a name are escaped: " + line.value_or(""));
        check(line.has_value() && fieldsOf(*line).value("account", "") == name,
              "the name can be read back unchanged");
        const auto broken = log.lineFor(refusal("bad\xff\xc3"), start);
        check(broken.has_value() && onlyPrintableAscii(*broken) && fieldsOf(*broken).is_object(),
              "a name that is not valid UTF-8 still gives a line: " + broken.value_or(""));
        const auto longName = log.lineFor(refusal(std::string(100000, 'a')), start);
        check(longName.has_value()
              && fieldsOf(*longName).value("account", "").size() == RefusedRequestLog::longestAccount,
              "a very long name is cut");
    }
    {
        RefusedRequestLog log;
        log.lineFor(refusal("first"), start);
        for (size_t i = 0; i < RefusedRequestLog::remembered; ++i) {
            log.lineFor(refusal("account-" + std::to_string(i)), start);
            log.lineFor(refusal("busy"), start);
        }
        check(!log.lineFor(refusal("busy"), start).has_value(),
              "a caller in a loop stays limited while others come and go");
        check(log.lineFor(refusal("first"), start).has_value(), "the oldest refusal is forgotten when the list is full");
    }

    {
        using NMC::Server::onOneLine;
        check(onOneLine("/k8s/list") == "/k8s/list" && onOneLine("caf\xc3\xa9").size() == 5,
              "text without control characters is unchanged");
        check(onOneLine("a\r\nb\tc") == "a  b c", "line breaks and tabs become spaces");
        check(onOneLine(std::string("a\0\x1b[2K\x7f", 7)) == "a  [2K ", "other control characters become spaces");
    }

    if (failures > 0) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all refused request log checks passed\n";
    return 0;
}
