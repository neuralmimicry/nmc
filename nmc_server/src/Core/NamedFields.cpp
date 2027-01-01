// NamedFields.cpp
#include "NamedFields.h"

#include <algorithm>
#include <regex>

namespace NMC::Server {

    namespace {
        bool contains(const std::vector<std::string>& names, const std::string& name) {
            return std::find(names.begin(), names.end(), name) != names.end();
        }

        bool isShortValue(const nlohmann::json& value) {
            static const std::regex identifier(R"([A-Za-z0-9][A-Za-z0-9._/:-]{0,31})");
            if (value.is_string()) {
                const auto& text = value.get_ref<const std::string&>();
                return text.size() <= 32 && std::regex_match(text, identifier);
            }
            return value.is_number() || value.is_boolean() || value.is_null();
        }

        bool isPlainValue(const nlohmann::json& value) {
            return value.is_array() ? value.size() <= 50 && std::all_of(value.begin(), value.end(), isShortValue)
                                    : isShortValue(value);
        }
    }

    nlohmann::json namedFields(const std::string& body,
                               const std::vector<std::string>& values,
                               const std::vector<std::string>& texts) {
        nlohmann::json named = nlohmann::json::object();
        const auto request = nlohmann::json::parse(body, nullptr, false);
        if (!request.is_object()) {
            return named;
        }
        size_t others = 0;
        for (const auto& field : request.items()) {
            const auto& value = field.value();
            if (contains(values, field.key()) && isPlainValue(value)) {
                named[field.key()] = value;
            } else if (contains(values, field.key()) || contains(texts, field.key())) {
                named[field.key() + "_length"] = value.is_string() ? value.get_ref<const std::string&>().size()
                                                                   : value.dump().size();
            } else {
                ++others;
            }
        }
        if (others > 0) {
            named["other_fields"] = others;
        }
        return named;
    }

} // namespace NMC::Server
