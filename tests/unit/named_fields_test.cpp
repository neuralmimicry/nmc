// Unit tests for namedFields, which picks the request fields that go into the
// record of a change.

#include "../../nmc_server/src/Core/NamedFields.h"

#include <iostream>
#include <string>

namespace {
    using NMC::Server::namedFields;

    int failures = 0;

    void expect(const nlohmann::json& got, const std::string& wanted, const std::string& name) {
        const bool same = got == nlohmann::json::parse(wanted);
        std::cout << (same ? "ok   " : "FAIL ") << name << "\n";
        if (!same) {
            std::cout << "     got:    " << got.dump() << "\n     wanted: " << wanted << "\n";
            ++failures;
        }
    }

    std::string field(const nlohmann::json& value) {
        nlohmann::json body;
        body["a"] = value;
        return body.dump();
    }
} // namespace

int main() {
    expect(namedFields(R"({"a":1.5,"b":true,"c":null,"d":"BTC/USD","e":["x",2]})", {"a", "b", "c", "d", "e"}),
           R"({"a":1.5,"b":true,"c":null,"d":"BTC/USD","e":["x",2]})", "values as they are");
    expect(namedFields(R"({"a":1,"reason":"words","password":"secret","b":2})", {"a"}, {"reason"}),
           R"({"a":1,"reason_length":5,"other_fields":2})", "length of a text, number of the other fields");
    expect(namedFields(R"({"reason":"word"})", {}, {"reason"}), R"({"reason_length":4})",
           "a text is never written, however short");
    expect(namedFields(R"({"reason":{"b":1}})", {}, {"reason"}), R"({"reason_length":7})",
           "length of a text field that is no string");

    expect(namedFields(field(std::string(32, 'x')), {"a"}), field(std::string(32, 'x')), "an identifier of 32 letters");
    for (const std::string& text : {std::string(33, 'x'), std::string("two words"), std::string("line\nbreak"),
                                    std::string("line\n"), std::string("a=b"), std::string("\xc3\xa9"),
                                    std::string(1000000, 'x')}) {
        expect(namedFields(field(text), {"a"}), R"({"a_length":)" + std::to_string(text.size()) + "}",
               "length of a value that is no identifier (" + std::to_string(text.size()) + " bytes)");
    }
    expect(namedFields(R"({"a":""})", {"a"}), R"({"a_length":0})", "length of an empty value");
    expect(namedFields(R"({"a":{"b":1}})", {"a"}), R"({"a_length":7})", "length of an object");
    expect(namedFields(R"({"a":["x","two words"]})", {"a"}), R"({"a_length":17})", "length of a list with other values");
    expect(namedFields(R"({"a":[["x"]]})", {"a"}), R"({"a_length":7})", "length of a list of lists");

    const nlohmann::json fifty(50, 1);
    const nlohmann::json more(51, 1);
    expect(namedFields(field(fifty), {"a"}), field(fifty), "a list of 50");
    expect(namedFields(field(more), {"a"}), R"({"a_length":103})", "length of a list of 51");

    for (const std::string body : {"", "[1]", R"("a")", "a=1", R"({"a":1)"}) {
        expect(namedFields(body, {"a"}), "{}", "nothing from a body that is no JSON object: " + body);
    }

    if (failures > 0) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all named field checks passed\n";
    return 0;
}
