#include "ProtocolType.hpp"

std::string_view protocolNameOf(ProtocolType type) {
    for (const auto& entry : kProtocolNames) {
        if (entry.type == type) return entry.name;
    }
    return "UNKNOWN";
}

std::optional<ProtocolType> parseProtocolName(std::string_view text) {
    for (const auto& entry : kProtocolNames) {
        if (entry.name == text) return entry.type;
    }
    return std::nullopt;
}
