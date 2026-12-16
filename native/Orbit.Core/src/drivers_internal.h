#pragma once
// Small text helpers shared by drivers.cpp and driver_vendors.cpp.
#include <cctype>
#include <string>

namespace orbit::drivers {

inline std::string lower(std::string v) {
    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return v;
}
inline std::string upper(std::string v) {
    for (auto& c : v) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return v;
}

}  // namespace orbit::drivers
