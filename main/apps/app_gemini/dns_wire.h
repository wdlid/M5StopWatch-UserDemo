/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
// RFC 8484 DNS wireformat helpers. Pure functions with no ESP-IDF dependency
// so they can be compiled by the host unit tests in test/.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace gemini {

constexpr uint16_t DNS_TYPE_A   = 1;
constexpr uint16_t DNS_CLASS_IN = 1;

struct DnsLookupResult {
    std::vector<std::string> ipv4Addrs;
    std::vector<std::string> ipv4Hints;

    void merge(const DnsLookupResult& other)
    {
        for (const auto& ip : other.ipv4Addrs) {
            if (std::find(ipv4Addrs.begin(), ipv4Addrs.end(), ip) == ipv4Addrs.end()) {
                ipv4Addrs.push_back(ip);
            }
        }
        for (const auto& ip : other.ipv4Hints) {
            if (std::find(ipv4Hints.begin(), ipv4Hints.end(), ip) == ipv4Hints.end()) {
                ipv4Hints.push_back(ip);
            }
        }
    }

    std::string firstIpv4() const
    {
        if (!ipv4Addrs.empty()) return ipv4Addrs.front();
        if (!ipv4Hints.empty()) return ipv4Hints.front();
        return {};
    }
};

inline uint16_t read_u16_be(const uint8_t* p)
{
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

inline bool skip_dns_name(const uint8_t* buf, std::size_t len, std::size_t& offset)
{
    std::size_t jumps = 0;
    while (true) {
        if (offset >= len) {
            return false;
        }
        uint8_t b = buf[offset];
        if (b == 0) {
            offset += 1;
            return true;
        } else if ((b & 0xC0) == 0xC0) {
            if (offset + 2 > len) {
                return false;
            }
            offset += 2;
            return true;
        } else if ((b & 0xC0) != 0) {
            return false;
        } else {
            std::size_t label_len = b;
            if (offset + 1 + label_len > len) {
                return false;
            }
            offset += 1 + label_len;
        }
        if (++jumps > 128) {
            return false;
        }
    }
}

inline bool buildDnsQuery(const std::string& domain, uint16_t qtype, std::vector<uint8_t>& outPacket)
{
    std::string trimmed = domain;
    while (!trimmed.empty() && (trimmed.back() == '.' || trimmed.back() == ' ')) {
        trimmed.pop_back();
    }
    if (trimmed.empty()) {
        return false;
    }

    outPacket = {
        0x12, 0x34,  // ID
        0x01, 0x00,  // Flags (RD=1)
        0x00, 0x01,  // QDCOUNT = 1
        0x00, 0x00,  // ANCOUNT = 0
        0x00, 0x00,  // NSCOUNT = 0
        0x00, 0x00,  // ARCOUNT = 0
    };

    std::size_t start = 0;
    while (start < trimmed.size()) {
        std::size_t dot   = trimmed.find('.', start);
        std::string label = (dot == std::string::npos) ? trimmed.substr(start) : trimmed.substr(start, dot - start);
        if (label.empty() || label.size() > 63) {
            return false;
        }
        outPacket.push_back(static_cast<uint8_t>(label.size()));
        outPacket.insert(outPacket.end(), label.begin(), label.end());
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    outPacket.push_back(0x00);

    outPacket.push_back(static_cast<uint8_t>((qtype >> 8) & 0xFF));
    outPacket.push_back(static_cast<uint8_t>(qtype & 0xFF));
    outPacket.push_back(static_cast<uint8_t>((DNS_CLASS_IN >> 8) & 0xFF));
    outPacket.push_back(static_cast<uint8_t>(DNS_CLASS_IN & 0xFF));
    return true;
}

inline bool parseDnsResponse(const uint8_t* packet, std::size_t len, DnsLookupResult& outResult)
{
    if (packet == nullptr || len < 12) {
        return false;
    }

    uint16_t qdcount = read_u16_be(packet + 4);
    uint16_t ancount = read_u16_be(packet + 6);

    std::size_t offset = 12;
    for (uint16_t i = 0; i < qdcount; ++i) {
        if (!skip_dns_name(packet, len, offset) || offset + 4 > len) {
            return false;
        }
        offset += 4;
    }

    for (uint16_t i = 0; i < ancount; ++i) {
        if (!skip_dns_name(packet, len, offset) || offset + 10 > len) {
            return false;
        }

        uint16_t rtype    = read_u16_be(packet + offset);
        uint16_t rdlength = read_u16_be(packet + offset + 8);
        offset += 10;

        if (offset + rdlength > len) {
            return false;
        }

        const uint8_t* rdata = packet + offset;
        offset += rdlength;

        if (rtype == DNS_TYPE_A && rdlength == 4) {
            char ip_buf[20] = {};
            std::snprintf(ip_buf, sizeof(ip_buf), "%u.%u.%u.%u", rdata[0], rdata[1], rdata[2], rdata[3]);
            std::string ip_str(ip_buf);
            if (std::find(outResult.ipv4Addrs.begin(), outResult.ipv4Addrs.end(), ip_str) ==
                outResult.ipv4Addrs.end()) {
                outResult.ipv4Addrs.push_back(ip_str);
            }
        }
    }

    return true;
}

}  // namespace gemini