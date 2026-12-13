#pragma once
#include <stddef.h>
#include <stdint.h>

// Arduino String::toInt accepts signs, prefixes and non-numeric day zero.
namespace course_http {
inline bool decimal(const char* text, size_t length, uint32_t& value) {
    if (!text || !length || length > 10) return false;
    uint32_t result = 0;
    for (size_t i = 0; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        const unsigned digit = text[i] - '0';
        if (result > (UINT32_MAX - digit) / 10) return false;
        result = result * 10 + digit;
    }
    value = result;
    return true;
}
} // namespace course_http
