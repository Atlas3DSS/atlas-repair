#include "atlas_repair/types.hpp"
#include <stdexcept>

namespace atlas_repair {

Mode parse_mode(const std::string& s) {
    if (s == "audit") return Mode::Audit;
    if (s == "standard") return Mode::Standard;
    if (s == "union") return Mode::Union;
    if (s == "auto") return Mode::Auto;
    throw std::invalid_argument("Invalid mode '" + s + "' (expected audit|standard|union|auto)");
}

const char* to_string(Mode mode) {
    switch (mode) {
        case Mode::Audit:    return "audit";
        case Mode::Standard: return "standard";
        case Mode::Union:    return "union";
        case Mode::Auto:     return "auto";
    }
    throw std::invalid_argument("Unknown Mode enum value");
}

} // namespace atlas_repair
