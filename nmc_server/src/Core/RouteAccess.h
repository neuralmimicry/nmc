// RouteAccess.h
// The service_access claim every NMC API route needs (G5).
//
// Before G5 the requirement came from a chain of path checks whose last line
// sent every unlisted write to continuum:use, so new or forgotten routes
// (VM, Kubernetes cluster, bucket and SSH-key deletes among them) needed
// only use. Every registered route now has an explicit rule here, a unit
// test fails when a registration has no rule, and a route without a rule
// needs continuum:control for anything but GET/HEAD.
#pragma once

#include <string>
#include <vector>

namespace NMC::Server::RouteAccess {

    // One API route: the method and the pattern exactly as registered with
    // httplib, and the claim a caller needs.
    struct Rule {
        const char* method;            // GET, POST, PUT or DELETE
        const char* pattern;           // the registered path or regex, verbatim
        bool regex;                    // the pattern is a regex (httplib full-matches it)
        const char* serviceKey;        // "" = no service_access check (public pages, /auth/session)
        const char* accessLevel;       // observe, use or control; "" when serviceKey is ""
        const char* legacyAccessLevel; // what the route needed before G5 raised it; "" if unchanged
    };

    struct Requirement {
        std::string serviceKey;
        std::string accessLevel;
        std::string legacyAccessLevel;
        bool mapped = false; // false: no rule matched and the method default applied
        std::string pattern; // the matched rule's pattern; "" when no rule matched
    };

    // Every rule, in match order. Exact rules are looked up first, so an
    // exact rule can refine a regex route (POST /aarnn/proxy/runtime).
    const std::vector<Rule>& rules();

    // The requirement for one request. HEAD is answered by GET handlers, so
    // it needs what GET needs. Without a rule, GET and HEAD need
    // continuum:observe and every other method needs continuum:control.
    Requirement requirementFor(const std::string& method, const std::string& path);

    // NMC_AUTHZ_TIGHTENED_ROUTES=warn is the rollout phase for G5: a caller
    // that holds a raised route's legacy level, but not its new one, is let
    // through and logged. Anything else (unset, "enforce", unknown) enforces.
    bool tightenedRoutesWarnOnly();

    // The parser behind tightenedRoutesWarnOnly, for tests: true only for
    // "warn" (any case, surrounding whitespace ignored).
    bool warnOnlyFromValue(const char* value);

} // namespace NMC::Server::RouteAccess
