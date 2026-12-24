#pragma once
#include <string>

namespace tmvs_mp {
namespace photo {

inline bool active() { return false; }
inline void toggle() {}
inline void request(bool = false) {}
inline bool& splitOn() {
    static bool s_on = false;
    return s_on;
}
inline float& splitPosition() {
    static float s_pos = 0.5f;
    return s_pos;
}
inline std::string& splitPreset() {
    static std::string s_preset;
    return s_preset;
}

} // namespace photo
} // namespace tmvs_mp
