/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
// Host unit tests for pure firmware logic (no ESP-IDF required).
// Build & run via test/run_tests.sh; executed in CI by build-firmware.yml.
#include <hal/hal.h>  // host stub (test/stubs/hal/hal.h)
#include <hal/hal_types.h>
#include <apps/app_gemini/dns_wire.h>
#include <apps/app_gemini/ws_url.h>
#include <apps/app_setup/workers/version.h>
#include "model/stopwatch.h"

#include <cstdio>
#include <string>
#include <vector>

static int g_checks   = 0;
static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failures++;                                                        \
            std::printf("  FAIL %s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                                   \
    do {                                                                                 \
        g_checks++;                                                                      \
        if (!((a) == (b))) {                                                             \
            g_failures++;                                                                \
            std::printf("  FAIL %s:%d: CHECK_EQ(%s, %s)\n", __FILE__, __LINE__, #a, #b); \
        }                                                                                \
    } while (0)

using gemini::DnsLookupResult;
using setup_workers::Version;

/* ------------------------------------------------------------------ */
/* Version::parse                                                      */
/* ------------------------------------------------------------------ */

static void test_version_parse()
{
    std::printf("Version::parse\n");

    Version v = Version::parse("V1.2.3");
    CHECK_EQ(v.major, 1);
    CHECK_EQ(v.minor, 2);
    CHECK_EQ(v.patch, 3);

    v = Version::parse("1.2.3");
    CHECK_EQ(v.major, 1);
    CHECK_EQ(v.minor, 2);
    CHECK_EQ(v.patch, 3);

    v = Version::parse("v0.39");
    CHECK_EQ(v.major, 0);
    CHECK_EQ(v.minor, 39);
    CHECK_EQ(v.patch, 0);

    v = Version::parse("  v2.0");
    CHECK_EQ(v.major, 2);
    CHECK_EQ(v.minor, 0);
    CHECK_EQ(v.patch, 0);

    v = Version::parse("V10.20.30");
    CHECK_EQ(v.major, 10);
    CHECK_EQ(v.minor, 20);
    CHECK_EQ(v.patch, 30);

    v = Version::parse("1.2.3.4");  // extra parts ignored
    CHECK_EQ(v.major, 1);
    CHECK_EQ(v.minor, 2);
    CHECK_EQ(v.patch, 3);

    v = Version::parse("garbage");  // no digits -> all zero
    CHECK_EQ(v.major, 0);
    CHECK_EQ(v.minor, 0);
    CHECK_EQ(v.patch, 0);

    v = Version::parse("");
    CHECK_EQ(v.major, 0);
    CHECK_EQ(v.minor, 0);
    CHECK_EQ(v.patch, 0);

    // Ordering
    CHECK(Version::parse("1.2.3") > Version::parse("1.2.2"));
    CHECK(Version::parse("1.10.0") > Version::parse("1.9.9"));
    CHECK(Version::parse("2.0.0") > Version::parse("1.99.99"));
    CHECK(Version::parse("1.2.3") <= Version::parse("1.2.3"));
    CHECK(Version::parse("1.2.3") <= Version::parse("1.2.4"));
    CHECK(!(Version::parse("1.2.4") <= Version::parse("1.2.3")));
}

/* ------------------------------------------------------------------ */
/* parse_ws_url                                                        */
/* ------------------------------------------------------------------ */

static void test_parse_ws_url()
{
    std::printf("parse_ws_url\n");

    bool tls      = false;
    uint16_t port = 0;
    std::string host;
    std::string path;

    CHECK(gemini::parse_ws_url("wss://example.com/path", tls, host, port, path));
    CHECK(tls);
    CHECK_EQ(host, std::string("example.com"));
    CHECK_EQ(port, 443);
    CHECK_EQ(path, std::string("/path"));

    CHECK(gemini::parse_ws_url("ws://host:8080/x", tls, host, port, path));
    CHECK(!tls);
    CHECK_EQ(host, std::string("host"));
    CHECK_EQ(port, 8080);
    CHECK_EQ(path, std::string("/x"));

    CHECK(gemini::parse_ws_url("https://a.com", tls, host, port, path));
    CHECK(tls);
    CHECK_EQ(host, std::string("a.com"));
    CHECK_EQ(port, 443);
    CHECK_EQ(path, std::string("/"));

    CHECK(gemini::parse_ws_url("http://a.com?q=1", tls, host, port, path));
    CHECK(!tls);
    CHECK_EQ(host, std::string("a.com"));
    CHECK_EQ(port, 80);
    CHECK_EQ(path, std::string("/?q=1"));

    CHECK(gemini::parse_ws_url("https://a.com:8443/p?q", tls, host, port, path));
    CHECK(tls);
    CHECK_EQ(port, 8443);
    CHECK_EQ(path, std::string("/p?q"));

    CHECK(gemini::parse_ws_url("  wss://a.com  ", tls, host, port, path));  // trimmed
    CHECK_EQ(host, std::string("a.com"));

    CHECK(gemini::parse_ws_url("WSS://A.COM/x", tls, host, port, path));  // scheme case-insensitive
    CHECK(tls);
    CHECK_EQ(host, std::string("A.COM"));

    CHECK(!gemini::parse_ws_url("ftp://a.com", tls, host, port, path));
    CHECK(!gemini::parse_ws_url("wss://", tls, host, port, path));
    CHECK(!gemini::parse_ws_url("not a url", tls, host, port, path));

    CHECK(gemini::parse_ws_url("ws://a.com:99999", tls, host, port, path));  // invalid port -> default
    CHECK_EQ(port, 80);
}

/* ------------------------------------------------------------------ */
/* DNS wire format                                                     */
/* ------------------------------------------------------------------ */

static void append_dns_name(std::vector<uint8_t>& pkt, const std::vector<std::string>& labels)
{
    for (const auto& label : labels) {
        pkt.push_back(static_cast<uint8_t>(label.size()));
        pkt.insert(pkt.end(), label.begin(), label.end());
    }
    pkt.push_back(0x00);
}

static std::vector<uint8_t> make_dns_response(uint16_t ancount, const std::vector<std::string>& answer_name,
                                              uint16_t rtype, const std::vector<uint8_t>& rdata, bool use_pointer)
{
    std::vector<uint8_t> pkt = {
        0x12,
        0x34,  // ID
        0x81,
        0x80,  // Flags (QR, RD, RA)
        0x00,
        0x01,  // QDCOUNT = 1
        static_cast<uint8_t>(ancount >> 8),
        static_cast<uint8_t>(ancount & 0xFF),  // ANCOUNT
        0x00,
        0x00,
        0x00,
        0x00  // NSCOUNT, ARCOUNT
    };

    append_dns_name(pkt, {"example", "com"});
    pkt.insert(pkt.end(), {0x00, 0x01, 0x00, 0x01});  // QTYPE=A, QCLASS=IN

    if (use_pointer) {
        pkt.insert(pkt.end(), {0xC0, 0x0C});  // compression pointer to question name
    } else {
        append_dns_name(pkt, answer_name);
    }

    pkt.push_back(static_cast<uint8_t>(rtype >> 8));
    pkt.push_back(static_cast<uint8_t>(rtype & 0xFF));
    pkt.insert(pkt.end(), {0x00, 0x01});              // CLASS=IN
    pkt.insert(pkt.end(), {0x00, 0x00, 0x00, 0x24});  // TTL=36
    pkt.push_back(static_cast<uint8_t>(rdata.size() >> 8));
    pkt.push_back(static_cast<uint8_t>(rdata.size() & 0xFF));  // RDLENGTH
    pkt.insert(pkt.end(), rdata.begin(), rdata.end());

    return pkt;
}

static void test_dns_wire()
{
    std::printf("DNS wire format\n");

    // buildDnsQuery: standard packet layout
    std::vector<uint8_t> query;
    CHECK(gemini::buildDnsQuery("example.com", 1, query));
    const std::vector<uint8_t> expected_query = {0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
                                                 0x00, 0x00, 0x07, 'e',  'x',  'a',  'm',  'p',  'l',  'e',
                                                 0x03, 'c',  'o',  'm',  0x00, 0x00, 0x01, 0x00, 0x01};
    CHECK(query == expected_query);

    // Trailing dot / spaces are trimmed
    std::vector<uint8_t> query2;
    CHECK(gemini::buildDnsQuery("example.com.  ", 1, query2));
    CHECK(query2 == expected_query);

    CHECK(!gemini::buildDnsQuery("", 1, query));
    CHECK(!gemini::buildDnsQuery("a..b", 1, query));
    CHECK(!gemini::buildDnsQuery(std::string(64, 'a'), 1, query));  // label > 63
    CHECK(gemini::buildDnsQuery(std::string(63, 'a'), 1, query));   // label == 63 ok

    // parseDnsResponse: plain A record
    auto pkt = make_dns_response(1, {"example", "com"}, 1, {93, 184, 216, 34}, false);
    DnsLookupResult result;
    CHECK(gemini::parseDnsResponse(pkt.data(), pkt.size(), result));
    CHECK_EQ(result.ipv4Addrs.size(), 1u);
    if (!result.ipv4Addrs.empty()) {
        CHECK_EQ(result.ipv4Addrs[0], std::string("93.184.216.34"));
    }
    CHECK_EQ(result.firstIpv4(), std::string("93.184.216.34"));

    // Compression pointer in the answer name
    pkt = make_dns_response(1, {}, 1, {1, 2, 3, 4}, true);
    DnsLookupResult result2;
    CHECK(gemini::parseDnsResponse(pkt.data(), pkt.size(), result2));
    CHECK_EQ(result2.ipv4Addrs.size(), 1u);
    if (!result2.ipv4Addrs.empty()) {
        CHECK_EQ(result2.ipv4Addrs[0], std::string("1.2.3.4"));
    }

    // Duplicate A records are deduplicated
    pkt = make_dns_response(1, {"example", "com"}, 1, {93, 184, 216, 34}, false);
    {
        // Append the second response's answer section (header 12B + question 17B)
        auto second = make_dns_response(1, {"example", "com"}, 1, {93, 184, 216, 34}, false);
        pkt.insert(pkt.end(), second.begin() + 29, second.end());
        pkt[6] = 0x00;  // ANCOUNT = 2
        pkt[7] = 0x02;
    }
    DnsLookupResult result3;
    CHECK(gemini::parseDnsResponse(pkt.data(), pkt.size(), result3));
    CHECK_EQ(result3.ipv4Addrs.size(), 1u);

    // Non-A record (AAAA) parses but yields no IPv4
    std::vector<uint8_t> aaaa_rdata(16, 0x42);
    pkt = make_dns_response(1, {"example", "com"}, 28, aaaa_rdata, false);
    DnsLookupResult result4;
    CHECK(gemini::parseDnsResponse(pkt.data(), pkt.size(), result4));
    CHECK_EQ(result4.ipv4Addrs.size(), 0u);

    // No answers
    pkt = make_dns_response(0, {}, 1, {}, false);
    DnsLookupResult result5;
    CHECK(gemini::parseDnsResponse(pkt.data(), pkt.size(), result5));
    CHECK_EQ(result5.ipv4Addrs.size(), 0u);

    // Malformed inputs
    DnsLookupResult result6;
    CHECK(!gemini::parseDnsResponse(nullptr, 0, result6));
    CHECK(!gemini::parseDnsResponse(pkt.data(), 11, result6));  // header truncated
    CHECK(!gemini::parseDnsResponse(pkt.data(), 1, result6));

    // rdlength beyond packet end
    pkt = make_dns_response(1, {"example", "com"}, 1, {93, 184, 216, 34}, false);
    pkt.resize(pkt.size() - 2);  // chop off rdata tail
    DnsLookupResult result7;
    CHECK(!gemini::parseDnsResponse(pkt.data(), pkt.size(), result7));

    // merge()
    DnsLookupResult a;
    a.ipv4Addrs = {"1.1.1.1", "2.2.2.2"};
    DnsLookupResult b;
    b.ipv4Addrs = {"2.2.2.2", "3.3.3.3"};
    b.ipv4Hints = {"9.9.9.9"};
    a.merge(b);
    CHECK_EQ(a.ipv4Addrs.size(), 3u);
    CHECK_EQ(a.ipv4Hints.size(), 1u);
}

/* ------------------------------------------------------------------ */
/* Alarm storage sanitize + wakeup math                                */
/* ------------------------------------------------------------------ */

static void test_alarm_sanitize()
{
    std::printf("alarm storage sanitize\n");

    // Valid snapshot passes through unchanged
    AlarmStorageSnapshot src = make_default_alarm_snapshot();
    src.count                = 2;
    src.alarms[0]            = {8, 0, 1, 0};
    src.alarms[1]            = {23, 59, 0, 0};
    bool changed             = true;
    auto out                 = sanitize_alarm_snapshot(src, changed);
    CHECK(!changed);
    CHECK_EQ(out.count, 2);
    CHECK_EQ(out.alarms[0].hour, 8);
    CHECK_EQ(out.alarms[1].minute, 59);

    // Unsupported version -> emptied
    src           = make_default_alarm_snapshot();
    src.version   = 2;
    src.count     = 1;
    src.alarms[0] = {8, 0, 1, 0};
    changed       = false;
    out           = sanitize_alarm_snapshot(src, changed);
    CHECK(changed);
    CHECK_EQ(out.count, 0);

    // Count over capacity -> clamped
    src       = make_default_alarm_snapshot();
    src.count = AlarmStorageSnapshot::maxAlarmCount + 1;
    for (std::size_t i = 0; i < AlarmStorageSnapshot::maxAlarmCount; ++i) {
        src.alarms[i] = {static_cast<uint8_t>(i), 0, 1, 0};
    }
    changed = false;
    out     = sanitize_alarm_snapshot(src, changed);
    CHECK(changed);
    CHECK_EQ(out.count, AlarmStorageSnapshot::maxAlarmCount);

    // Invalid entries are dropped
    src           = make_default_alarm_snapshot();
    src.count     = 4;
    src.alarms[0] = {24, 0, 1, 0};  // hour out of range
    src.alarms[1] = {8, 60, 1, 0};  // minute out of range
    src.alarms[2] = {8, 0, 2, 0};   // enabled out of range
    src.alarms[3] = {8, 30, 1, 0};  // valid
    changed       = false;
    out           = sanitize_alarm_snapshot(src, changed);
    CHECK(changed);
    CHECK_EQ(out.count, 1);
    CHECK_EQ(out.alarms[0].minute, 30);

    // Reserved fields set -> kept but flagged as changed
    src           = make_default_alarm_snapshot();
    src.reserved  = 3;
    src.count     = 1;
    src.alarms[0] = {8, 0, 1, 7};
    changed       = false;
    out           = sanitize_alarm_snapshot(src, changed);
    CHECK(changed);
    CHECK_EQ(out.count, 1);
    CHECK_EQ(out.alarms[0].reserved, 0);
}

static void test_alarm_wakeup()
{
    std::printf("alarm wakeup math\n");

    AlarmStorageSnapshot snap = make_default_alarm_snapshot();

    // No alarms
    CHECK_EQ(next_alarm_wakeup_seconds(snap, 25200), 0u);

    // Alarm at 08:00, now 07:00 -> 3600s minus 20s early-wake margin
    snap.count     = 1;
    snap.alarms[0] = {8, 0, 1, 0};
    CHECK_EQ(next_alarm_wakeup_seconds(snap, 7 * 3600), 3580u);

    // Alarm already passed today -> wraps to tomorrow
    CHECK_EQ(next_alarm_wakeup_seconds(snap, 9 * 3600), 82780u);

    // Alarm exactly now -> full day minus margin
    CHECK_EQ(next_alarm_wakeup_seconds(snap, 8 * 3600), 86380u);

    // Nearest alarm wins
    snap.count     = 2;
    snap.alarms[0] = {8, 0, 1, 0};
    snap.alarms[1] = {7, 30, 1, 0};
    CHECK_EQ(next_alarm_wakeup_seconds(snap, 7 * 3600), 1780u);

    // Disabled and invalid alarms are ignored
    snap.count     = 2;
    snap.alarms[0] = {8, 0, 0, 0};   // disabled
    snap.alarms[1] = {99, 0, 1, 0};  // invalid
    CHECK_EQ(next_alarm_wakeup_seconds(snap, 7 * 3600), 0u);

    // Margin clamp: alarm 10s away -> minimum 1s
    snap.count     = 1;
    snap.alarms[0] = {8, 0, 1, 0};
    CHECK_EQ(next_alarm_wakeup_seconds(snap, 8 * 3600 - 10), 1u);
}

/* ------------------------------------------------------------------ */
/* tm_to_utc_time (timegm replacement)                                 */
/* ------------------------------------------------------------------ */

static std::tm make_utc_tm(int year, int month, int day, int hour, int minute, int second)
{
    std::tm t  = {};
    t.tm_year  = year - 1900;
    t.tm_mon   = month - 1;
    t.tm_mday  = day;
    t.tm_hour  = hour;
    t.tm_min   = minute;
    t.tm_sec   = second;
    t.tm_isdst = 0;
    return t;
}

static void test_tm_to_utc_time()
{
    std::printf("tm_to_utc_time\n");

    CHECK_EQ(tm_to_utc_time(make_utc_tm(1970, 1, 1, 0, 0, 0)), 0);
    CHECK_EQ(tm_to_utc_time(make_utc_tm(1970, 1, 2, 0, 0, 0)), 86400);
    CHECK_EQ(tm_to_utc_time(make_utc_tm(2000, 1, 1, 0, 0, 0)), 946684800);
    CHECK_EQ(tm_to_utc_time(make_utc_tm(2000, 3, 1, 0, 0, 0)), 951868800);  // 2000 is a leap year
    CHECK_EQ(tm_to_utc_time(make_utc_tm(2024, 1, 1, 0, 0, 0)), 1704067200);
    CHECK_EQ(tm_to_utc_time(make_utc_tm(2024, 2, 29, 12, 0, 0)), 1709208000);  // leap day
    CHECK_EQ(tm_to_utc_time(make_utc_tm(2038, 1, 19, 3, 14, 7)), 2147483647);  // int32 boundary
    CHECK_EQ(tm_to_utc_time(make_utc_tm(1969, 12, 31, 23, 59, 59)), -1);
    CHECK_EQ(tm_to_utc_time(make_utc_tm(1969, 12, 31, 0, 0, 0)), -86400);
}

/* ------------------------------------------------------------------ */
/* DateYmd / TimeHms                                                   */
/* ------------------------------------------------------------------ */

static void test_date_time_types()
{
    std::printf("DateYmd / TimeHms\n");

    CHECK(DateYmd::isLeapYear(2024));
    CHECK(!DateYmd::isLeapYear(2023));
    CHECK(!DateYmd::isLeapYear(1900));
    CHECK(DateYmd::isLeapYear(2000));
    CHECK(!DateYmd::isLeapYear(2100));

    CHECK_EQ(DateYmd::daysInMonth(2024, 2), 29);
    CHECK_EQ(DateYmd::daysInMonth(2023, 2), 28);
    CHECK_EQ(DateYmd::daysInMonth(2026, 1), 31);
    CHECK_EQ(DateYmd::daysInMonth(2026, 4), 30);
    CHECK_EQ(DateYmd::daysInMonth(2026, 12), 31);
    CHECK_EQ(DateYmd::daysInMonth(2026, 0), 0);
    CHECK_EQ(DateYmd::daysInMonth(2026, 13), 0);

    CHECK((DateYmd{2024, 2, 29}).isValid());
    CHECK(!(DateYmd{2023, 2, 29}).isValid());
    CHECK(!(DateYmd{2026, 4, 31}).isValid());
    CHECK(!(DateYmd{2026, 0, 1}).isValid());
    CHECK(!(DateYmd{2026, 1, 0}).isValid());
    CHECK(!(DateYmd{1999, 1, 1}).isValid());
    CHECK(!(DateYmd{2100, 1, 1}).isValid());
    CHECK((DateYmd{2026, 12, 31}).isValid());

    CHECK((TimeHms{23, 59, 59}).isValid());
    CHECK(!(TimeHms{24, 0, 0}).isValid());
    CHECK(!(TimeHms{0, 60, 0}).isValid());
    CHECK(!(TimeHms{0, 0, 60}).isValid());
}

/* ------------------------------------------------------------------ */
/* Stopwatch (via HAL stub)                                            */
/* ------------------------------------------------------------------ */

static void test_stopwatch()
{
    std::printf("Stopwatch\n");

    model::Stopwatch sw;
    sw.reset();
    GetHAL().set_millis(0);

    // start -> running from t=0
    sw.start();
    CHECK(sw.getState() == model::Stopwatch::State_t::Running);
    CHECK_EQ(sw.getElapsedTime(), 0u);
    CHECK(GetHAL().stopwatchRunning());

    GetHAL().set_millis(1500);
    CHECK_EQ(sw.getElapsedTime(), 1500u);

    // start() while running is a no-op
    sw.start();
    GetHAL().set_millis(2000);
    CHECK_EQ(sw.getElapsedTime(), 2000u);

    // pause freezes elapsed time
    sw.pause();
    CHECK(sw.getState() == model::Stopwatch::State_t::Paused);
    GetHAL().set_millis(5000);
    CHECK_EQ(sw.getElapsedTime(), 2000u);
    CHECK(!GetHAL().stopwatchRunning());

    // lap while paused does nothing
    sw.lap();
    CHECK_EQ(sw.getLaps().size(), 0u);

    // resume accumulates
    sw.start();
    GetHAL().set_millis(6000);
    CHECK_EQ(sw.getElapsedTime(), 3000u);

    // laps record cumulative time while running
    sw.lap();
    GetHAL().set_millis(7500);
    sw.lap();
    CHECK_EQ(sw.getLaps().size(), 2u);
    CHECK_EQ(sw.getLaps()[0], 3000u);
    CHECK_EQ(sw.getLaps()[1], 4500u);

    // reset clears everything
    sw.reset();
    CHECK(sw.getState() == model::Stopwatch::State_t::Stopped);
    CHECK_EQ(sw.getElapsedTime(), 0u);
    CHECK_EQ(sw.getLaps().size(), 0u);
    CHECK(!GetHAL().stopwatchRunning());

    // Formatting: HH:MM:SS.cc with zero -> 'O' substitution
    CHECK_EQ(sw.elapsedtimeToString(0), std::string("OO:OO:OO.OO"));
    CHECK_EQ(sw.elapsedtimeToString(3661500), std::string("O1:O1:O1.5O"));
    CHECK_EQ(sw.elapsedtimeToString(59990), std::string("OO:OO:59.99"));
}

int main()
{
    test_version_parse();
    test_parse_ws_url();
    test_dns_wire();
    test_alarm_sanitize();
    test_alarm_wakeup();
    test_tm_to_utc_time();
    test_date_time_types();
    test_stopwatch();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}