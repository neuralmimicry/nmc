// NamedFields.h
// The fields of a request that go into the record of a change.
#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace NMC::Server {

    // Reads a JSON object and returns
    //   - the fields named in values as they are, when they are a number, true,
    //     false, null, a short identifier (letters, digits and ._/:-, at most
    //     32) or a list of at most 50 of these;
    //   - "<name>_length", the length in bytes, for a field named in texts and
    //     for a value that does not have that form;
    //   - "other_fields", the number of fields with any other name.
    // A body that is not a JSON object gives an empty object.
    nlohmann::json namedFields(const std::string& body,
                               const std::vector<std::string>& values,
                               const std::vector<std::string>& texts = {});

} // namespace NMC::Server
