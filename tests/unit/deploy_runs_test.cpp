// Unit tests for DeployRuns: the allowlist, request validation, the queue
// file contract with the SwarmHPC deploy runner, and reading run statuses
// and logs. Uses a temporary spool directory only.

#include "../../nmc_server/src/Core/DeployRuns.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>

#ifndef NMC_DEPLOY_PLAYBOOKS_EXAMPLE
#error "NMC_DEPLOY_PLAYBOOKS_EXAMPLE must name packaging/deploy-playbooks.example.json"
#endif

namespace {
    namespace fs = std::filesystem;
    using namespace NMC::Server::DeployRuns;

    int failures = 0;

    void check(bool condition, const std::string& name) {
        std::cout << (condition ? "ok   " : "FAIL ") << name << "\n";
        if (!condition) ++failures;
    }

    std::string slurp(const fs::path& path) {
        std::ifstream in(path);
        std::stringstream buffer;
        buffer << in.rdbuf();
        return buffer.str();
    }

    void write(const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        out << text;
    }

    // 2026-12-16 09:30:00 UTC
    constexpr int64_t kNow = 1797413400000;
}

int main() {
    // ---- Allowlist ----------------------------------------------------------
    const Json example = Json::parse(slurp(NMC_DEPLOY_PLAYBOOKS_EXAMPLE));
    std::vector<Playbook> playbooks;
    std::string error;
    check(parseAllowlist(example, playbooks, error), "the packaged example allowlist parses");
    check(playbooks.size() == 3 && playbooks[0].name == "day2day"
              && playbooks[0].file == "continuum_tenant_day2day_site.yml",
          "playbooks are sorted by name and keep their file");

    std::vector<Playbook> rejected;
    check(!parseAllowlist(Json::object(), rejected, error), "an allowlist without playbooks is refused");
    check(!parseAllowlist(Json::parse(R"({"playbooks": {"Bad Name": {"file": "a.yml"}}})"), rejected, error),
          "a playbook name outside [a-z0-9-] is refused");
    check(!parseAllowlist(Json::parse(R"({"playbooks": {"x": {"file": "../site.yml"}}})"), rejected, error),
          "a playbook file with a path is refused");
    check(!parseAllowlist(Json::parse(R"({"playbooks": {"x": {"file": "site.sh"}}})"), rejected, error),
          "a playbook file that is not YAML is refused");
    check(!parseAllowlist(Json::parse(R"({"playbooks": {"x": {}}})"), rejected, error),
          "a playbook without a file is refused");

    // ---- Ids and text -------------------------------------------------------
    const std::string id = newRunId(kNow, 0x1a2b3c4d);
    check(id == "20261216T093000Z-1a2b3c4d", "run ids carry the UTC time and a random suffix");
    check(validRunId(id) && !validRunId("../etc") && !validRunId("20261216T093000Z-1A2B3C4D"),
          "run ids are validated strictly");
    check(sanitizeUtf8("ok\xff") == "ok\xEF\xBF\xBD", "invalid UTF-8 is replaced");
    check(sanitizeUtf8("caf\xC3\xA9") == "caf\xC3\xA9", "valid UTF-8 is kept");

    // ---- Queue --------------------------------------------------------------
    const fs::path spool = fs::temp_directory_path() / ("nmc-deploy-test-" + std::to_string(::getpid()));
    fs::remove_all(spool);
    fs::create_directories(spool / "queue");
    fs::create_directories(spool / "runs");

    Config config;
    config.enabled = true;
    config.spoolDir = spool.string();
    config.playbooks = playbooks;
    config.maxQueued = 2;
    Queue queue(config);

    Config disabledConfig = config;
    disabledConfig.enabled = false;
    check(Queue(disabledConfig).submit(Json::parse(R"({"playbook": "day2day"})"), "t", kNow, 1).status == 503,
          "a disabled queue refuses runs");
    check(queue.submit(Json::parse(R"({"playbook": "nope"})"), "t", kNow, 1).status == 404,
          "a playbook outside the allowlist is refused");
    check(queue.submit(Json::parse(R"({"playbook": "day2day", "extra_args": "-e x=1"})"), "t", kNow, 1).status == 400,
          "unknown fields (such as extra arguments) are refused");
    check(queue.submit(Json::parse(R"({"playbook": "day2day", "apply": "yes"})"), "t", kNow, 1).status == 400,
          "apply must be a boolean");

    const Response rehearsal = queue.submit(Json::parse(R"({"playbook": "day2day"})"), "tester", kNow, 0x1a2b3c4d);
    check(rehearsal.status == 202 && rehearsal.body["data"]["check"] == true,
          "a run without apply is queued as a rehearsal");
    const fs::path requestFile = spool / "queue" / (id + ".json");
    check(fs::is_regular_file(requestFile), "the request lands in the queue under its id");
    const Json request = Json::parse(slurp(requestFile));
    check(request["playbook"] == "day2day" && request["file"] == "continuum_tenant_day2day_site.yml"
              && request["check"] == true && request["requested_by"] == "tester"
              && request["source"] == "nmc-server",
          "the request names the playbook, its file, check mode and the requester");
    check((fs::status(requestFile).permissions() & fs::perms::others_all) == fs::perms::none,
          "the request is not readable by others");
    bool leftovers = false;
    for (const auto& entry : fs::directory_iterator(spool / "queue")) {
        if (entry.path().filename().string()[0] == '.') leftovers = true;
    }
    check(!leftovers, "no temporary file is left behind");

    const Response deploy = queue.submit(Json::parse(R"({"playbook": "refiner", "apply": true})"), "tester", kNow + 1000, 2);
    check(deploy.status == 202 && deploy.body["data"]["check"] == false, "apply=true queues a real deploy");
    check(queue.submit(Json::parse(R"({"playbook": "day2day"})"), "t", kNow + 2000, 3).status == 429,
          "a full queue refuses more runs");

    const Response queuedRun = queue.run(id);
    check(queuedRun.status == 200 && queuedRun.body["data"]["state"] == "queued", "a queued run reports queued");

    // The runner takes the first request: it moves it into runs/<id>/ and writes status and log.
    fs::create_directories(spool / "runs" / id);
    fs::rename(requestFile, spool / "runs" / id / "request.json");
    write(spool / "runs" / id / "status.json",
          R"({"id": ")" + id + R"(", "playbook": "day2day", "check": true, "state": "succeeded", "exit_code": 0,)"
              R"( "commit": "535b30d", "runner_secret_path": "/srv/x"})");
    std::string longLog;
    for (int line = 0; line < 2000; ++line) longLog += "TASK [line " + std::to_string(line) + "]\n";
    write(spool / "runs" / id / "log.txt", longLog);

    const Response finished = queue.run(id);
    check(finished.status == 200 && finished.body["data"]["state"] == "succeeded"
              && finished.body["data"]["commit"] == "535b30d",
          "a finished run reports the runner's state and commit");
    check(!finished.body["data"].contains("runner_secret_path"), "only the public status fields leave the server");

    const Response list = queue.runs(10);
    check(list.body["data"]["runs"].size() == 2 && list.body["data"]["runs"][0]["playbook"] == "refiner"
              && list.body["data"]["runs"][0]["state"] == "queued"
              && list.body["data"]["runs"][1]["state"] == "succeeded",
          "runs are listed newest first with queued and finished states");
    check(queue.runs(1).body["data"]["runs"].size() == 1, "the run list honours its limit");

    const Response tail = queue.log(id, 1024);
    const std::string text = tail.body["data"]["log"].get<std::string>();
    check(tail.status == 200 && tail.body["data"]["truncated"] == true && text.size() <= 1024
              && text.rfind("TASK [line ", 0) == 0 && text.find("TASK [line 1999]") != std::string::npos,
          "a long log returns its last whole lines");
    check(queue.log("20261216T093001Z-00000002", 1024).status == 404, "a run with no log yet returns 404");
    check(queue.run("bad").status == 400 && queue.log("../x", 10).status == 400, "bad ids are refused");

    fs::remove_all(spool);
    std::cout << (failures == 0 ? "all deploy run checks passed\n" : "deploy run checks FAILED\n");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
