#pragma once

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace jc {

struct PrintOptions {
    int elems = 50;       // list/dict/set elements per container
    int rows = 10;        // matrix rows
    int cols = 10;        // matrix columns
    int nodes = 1000;     // total printed values; 0 = unlimited
    bool quoteStrings = false;
    bool useRepr = false;
    bool twoDimensional = false;
};

struct PrintBudget {
    int remaining = 0;
    bool unlimited = true;

    explicit PrintBudget(const PrintOptions& options)
        : remaining(options.nodes), unlimited(options.nodes == 0) {}

    bool take() {
        if (unlimited) return true;
        if (remaining <= 0) return false;
        --remaining;
        return true;
    }
};

inline std::string formatDoubleShortest(double value) {
    char buffer[128];
    auto result = std::to_chars(buffer, buffer + sizeof(buffer), value,
                                std::chars_format::general);
    std::string text(buffer, result.ptr);
    if (std::isfinite(value) &&
        text.find('.') == std::string::npos &&
        text.find('e') == std::string::npos &&
        text.find('E') == std::string::npos) {
        text += ".0";
    }
    return text;
}

} // namespace jc
