// RequestBodySummary.cpp
#include "RequestBodySummary.h"

#include "LogText.h"

#include <nlohmann/json.hpp>

namespace NMC::Server {

    namespace {
        // In quotes, on one line and in ASCII.
        std::string quoted(const std::string& text, size_t longest) {
            return nlohmann::json(onOneLine(text.substr(0, longest)))
                    .dump(-1, ' ', true, nlohmann::json::error_handler_t::replace);
        }

        std::string fieldNames(const nlohmann::json& fields) {
            std::string names;
            size_t count = 0;
            for (const auto& field : fields.items()) {
                if (count++ < loggedFieldNames) {
                    names += (names.empty() ? "" : ",") + quoted(field.key(), longestLoggedFieldName);
                }
            }
            std::string text = " fields=[" + names + "]";
            if (count > loggedFieldNames) {
                text += " +" + std::to_string(count - loggedFieldNames) + " more";
            }
            return text;
        }

        // Method and path as the proxy reads them; a request without a path
        // is not passed on.
        std::string upstream(const nlohmann::json& request) {
            const auto path = request.find("path");
            if (path == request.end() || !path->is_string()) {
                return "";
            }
            const auto method = request.find("method");
            const std::string methodText = method != request.end() && method->is_string()
                    ? method->get<std::string>()
                    : "GET";
            const std::string target = path->get<std::string>();
            return " upstream=" + quoted(methodText + " " + target.substr(0, target.find_first_of("?#")),
                                         longestLoggedUpstream);
        }
    }

    std::string requestBodySummary(const std::string& path, const std::string& body, bool callerLetThrough) {
        if (body.empty()) {
            return "";
        }
        std::string summary = " size=" + std::to_string(body.size());
        if (!callerLetThrough) {
            return summary;
        }
        const auto json = nlohmann::json::parse(body, nullptr, false);
        if (!json.is_object()) {
            return summary;
        }
        summary += fieldNames(json);
        if (path.rfind("/aarnn/proxy/", 0) == 0) {
            summary += upstream(json);
        }
        return summary;
    }

} // namespace NMC::Server
