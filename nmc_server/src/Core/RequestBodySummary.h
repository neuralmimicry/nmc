// RequestBodySummary.h
// What the access log says about the body of a request: its size and, for a
// caller that was let through, the names of its fields. Never a value.
#pragma once

#include <cstddef>
#include <string>

namespace NMC::Server {

    // Limits for the parts that come from the caller, so that field names
    // and proxied paths cannot be used to write long text into the log.
    constexpr size_t loggedFieldNames = 20;
    constexpr size_t longestLoggedFieldName = 64; // bytes
    constexpr size_t longestLoggedUpstream = 256; // bytes

    // The text to add to the access log line, "" for a request without body:
    //
    //   size=61 fields=["location","name","type"]
    //
    // The fields are the top-level names of a JSON object, in alphabetical
    // order, with "+N more" after the first 20. They are left out, as is
    // everything but the size, unless callerLetThrough is true.
    //
    // For the AARNN proxy the body says which AARNN request is meant, so
    // upstream="POST /api/..." is added: its method and path, no query.
    std::string requestBodySummary(const std::string& path, const std::string& body, bool callerLetThrough);

} // namespace NMC::Server
