#ifndef JC2_VM_INTERNAL_PATH_UTILS_H
#define JC2_VM_INTERNAL_PATH_UTILS_H

#include <filesystem>
#include <string>

namespace jc {

inline std::filesystem::path to_path(const std::string& utf8_str) {
    return std::filesystem::path(reinterpret_cast<const char8_t*>(utf8_str.c_str()));
}
inline std::string from_path(const std::filesystem::path& p) {
    auto u8str = p.u8string();
    return std::string(u8str.begin(), u8str.end());
}

}  // namespace jc

#endif  // JC2_VM_INTERNAL_PATH_UTILS_H
