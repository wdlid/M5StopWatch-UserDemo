/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
// Firmware/release version parsing. Pure function with no ESP-IDF dependency
// so it can be compiled by the host unit tests in test/.
#pragma once
#include <cctype>
#include <cstddef>
#include <string_view>

namespace setup_workers {

struct Version {
    int major = 0;
    int minor = 0;
    int patch = 0;

    static Version parse(std::string_view str)
    {
        Version v;
        size_t i = 0;
        while (i < str.size() && (str[i] == ' ' || str[i] == 'v' || str[i] == 'V')) {
            i++;
        }
        int parts[3]   = {0, 0, 0};
        int part_idx   = 0;
        bool has_digit = false;
        while (i < str.size() && part_idx < 3) {
            if (std::isdigit(static_cast<unsigned char>(str[i]))) {
                parts[part_idx] = parts[part_idx] * 10 + (str[i] - '0');
                has_digit       = true;
            } else if (str[i] == '.') {
                part_idx++;
            } else {
                break;
            }
            i++;
        }
        if (has_digit) {
            v.major = parts[0];
            v.minor = parts[1];
            v.patch = parts[2];
        }
        return v;
    }

    bool operator>(const Version& o) const
    {
        if (major != o.major) return major > o.major;
        if (minor != o.minor) return minor > o.minor;
        return patch > o.patch;
    }

    bool operator<=(const Version& o) const
    {
        return !(*this > o);
    }
};

}  // namespace setup_workers