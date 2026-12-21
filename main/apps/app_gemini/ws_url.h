/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
// WebSocket/HTTPS URL parser. Pure function with no ESP-IDF dependency so it
// can be compiled by the host unit tests in test/.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace gemini {

inline bool parse_ws_url(const std::string& url, bool& isTls, std::string& host, uint16_t& port,
                         std::string& pathAndQuery)
{
    std::string trimmed = url;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front())))
        trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();

    std::size_t scheme_end = trimmed.find("://");
    if (scheme_end == std::string::npos) {
        return false;
    }
    std::string scheme = trimmed.substr(0, scheme_end);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (scheme == "wss" || scheme == "https") {
        isTls = true;
        port  = 443;
    } else if (scheme == "ws" || scheme == "http") {
        isTls = false;
        port  = 80;
    } else {
        return false;
    }

    std::size_t authority_start = scheme_end + 3;
    std::size_t path_start      = trimmed.find('/', authority_start);
    std::size_t query_start     = trimmed.find('?', authority_start);

    std::size_t host_port_end = std::string::npos;
    if (path_start != std::string::npos && query_start != std::string::npos) {
        host_port_end = std::min(path_start, query_start);
    } else if (path_start != std::string::npos) {
        host_port_end = path_start;
    } else if (query_start != std::string::npos) {
        host_port_end = query_start;
    }

    std::string authority = (host_port_end == std::string::npos)
                                ? trimmed.substr(authority_start)
                                : trimmed.substr(authority_start, host_port_end - authority_start);
    if (authority.empty()) {
        return false;
    }

    if (host_port_end == std::string::npos) {
        pathAndQuery = "/";
    } else if (trimmed[host_port_end] == '?') {
        pathAndQuery = "/" + trimmed.substr(host_port_end);
    } else {
        pathAndQuery = trimmed.substr(host_port_end);
    }

    std::size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        host            = authority.substr(0, colon);
        int parsed_port = std::atoi(authority.substr(colon + 1).c_str());
        if (parsed_port > 0 && parsed_port <= 65535) {
            port = static_cast<uint16_t>(parsed_port);
        }
    } else {
        host = authority;
    }

    return !host.empty();
}

}  // namespace gemini