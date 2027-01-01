// Unit tests for requestBodySummary, what the access log says about the
// body of a request.

#include "../../nmc_server/src/Core/RequestBodySummary.h"

#include <iostream>
#include <string>

namespace {
    using NMC::Server::requestBodySummary;

    int failures = 0;

    void expect(const std::string& got, const std::string& wanted, const std::string& name) {
        const bool same = got == wanted;
        std::cout << (same ? "ok   " : "FAIL ") << name << "\n";
        if (!same) {
            std::cout << "     got:    " << got << "\n     wanted: " << wanted << "\n";
            ++failures;
        }
    }

    std::string size(const std::string& body) {
        return " size=" + std::to_string(body.size());
    }
} // namespace

int main() {
    const std::string bucket = R"({"type":"t","name":"secret","location":{"inner":"secret"}})";
    expect(requestBodySummary("/bucket/create", "", true), "", "a request without body gives nothing");
    expect(requestBodySummary("/bucket/create", bucket, true), size(bucket) + R"( fields=["location","name","type"])",
           "size and top-level names, no value and no inner name");
    expect(requestBodySummary("/bucket/create", bucket, false), size(bucket), "size only for other callers");

    for (const std::string body : {R"(["secret"])", R"("secret")", "42", "password=secret", R"({"name":"secret")", "{}x"}) {
        expect(requestBodySummary("/bucket/create", body, true), size(body), "size only for " + body);
    }
    expect(requestBodySummary("/bucket/create", "{}", true), " size=2 fields=[]", "an empty object has no names");

    std::string body = "{";
    std::string names;
    for (int i = 10; i < 30; ++i) {
        body += "\"f" + std::to_string(i) + "\":1,";
        names += (names.empty() ? "\"f" : ",\"f") + std::to_string(i) + "\"";
    }
    const std::string twenty = body.substr(0, body.size() - 1) + "}";
    expect(requestBodySummary("/x", twenty, true), size(twenty) + " fields=[" + names + "]", "20 names are written");
    const std::string twentyTwo = body + R"("z1":1,"z2":1})";
    expect(requestBodySummary("/x", twentyTwo, true), size(twentyTwo) + " fields=[" + names + "] +2 more",
           "the rest is counted");

    const std::string longName = "{\"" + std::string(65, 'a') + "\":1}";
    expect(requestBodySummary("/x", longName, true), size(longName) + " fields=[\"" + std::string(64, 'a') + "\"]",
           "a name is cut at 64 bytes");
    const std::string oddName = R"({"a\n[WARN] \"b\u001b\u00e9":1})";
    expect(requestBodySummary("/x", oddName, true), size(oddName) + R"( fields=["a [WARN] \"b \u00e9"])",
           "a name stays on one line, in quotes and in ASCII");
    const std::string cutCharacter = "{\"" + std::string(63, 'a') + "\xc3\xa9\":1}";
    expect(requestBodySummary("/x", cutCharacter, true),
           size(cutCharacter) + " fields=[\"" + std::string(63, 'a') + "\\ufffd\"]",
           "a character cut in two does not stop the line");

    const std::string login = R"({"method":"POST","path":"/api/login?next=secret","json":{"password":"secret"}})";
    expect(requestBodySummary("/aarnn/proxy/runtime", login, true),
           size(login) + R"( fields=["json","method","path"] upstream="POST /api/login")",
           "a proxied request is named by method and path, without the query");
    expect(requestBodySummary("/aarnn/proxy/runtime", login, false), size(login), "but not for other callers");
    expect(requestBodySummary("/bucket/create", login, true), size(login) + R"( fields=["json","method","path"])",
           "and not on other routes");
    const std::string noMethod = R"({"path":"/api/status#secret\nx"})";
    expect(requestBodySummary("/aarnn/proxy/control", noMethod, true),
           size(noMethod) + R"( fields=["path"] upstream="GET /api/status")", "GET is the proxy's default");
    const std::string brokenPath = R"({"path":["secret"]})";
    expect(requestBodySummary("/aarnn/proxy/control", brokenPath, true), size(brokenPath) + R"( fields=["path"])",
           "a path that is not text is left out");
    const std::string longPath = "{\"path\":\"/" + std::string(1000, 'p') + "\"}";
    expect(requestBodySummary("/aarnn/proxy/control", longPath, true),
           size(longPath) + " fields=[\"path\"] upstream=\"GET /" + std::string(256 - 5, 'p') + "\"",
           "a long path is cut");

    if (failures > 0) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all request body summary checks passed\n";
    return 0;
}
