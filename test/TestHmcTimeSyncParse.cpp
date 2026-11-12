// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.
#include "oem/nvidia/hmc_time_sync_parse.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace std::chrono_literals;
using hmc_time_sync::Action;
using hmc_time_sync::decide;
using hmc_time_sync::formatIso8601Ms;
using hmc_time_sync::Inputs;
using hmc_time_sync::NtpInfo;
using hmc_time_sync::parseIso8601;
using hmc_time_sync::parseManagerDateTime;
using hmc_time_sync::parseNetworkProtocol;
using hmc_time_sync::sntpReplyUsable;

namespace
{
const std::string bmcLink = "172.31.13.241";

/** Parse a body the test expects to be a JSON object. */
NtpInfo parsed(const std::string& body)
{
    auto result = parseNetworkProtocol(body);
    EXPECT_TRUE(result.has_value());
    return result.value_or(NtpInfo{});
}

/** Parse a date-time the test expects to be valid. */
std::chrono::system_clock::time_point timeOf(const std::string& text)
{
    auto result = parseIso8601(text);
    EXPECT_TRUE(result.has_value()) << text;
    return result.value_or(std::chrono::system_clock::time_point{});
}

/** An NTP object as the HMC reports it. */
NtpInfo ntp(bool enabled, std::vector<std::string> servers,
            bool hasServers = true)
{
    NtpInfo info;
    info.present = true;
    info.enabled = enabled;
    info.hasServers = hasServers;
    info.servers = std::move(servers);
    return info;
}

/** The inputs of one run. */
Inputs run(bool probeOk, NtpInfo info,
           std::optional<std::chrono::milliseconds> offset = std::nullopt)
{
    Inputs in;
    in.probeOk = probeOk;
    in.ntp = std::move(info);
    in.linkAddress = bmcLink;
    in.hmcOffset = offset;
    return in;
}

/** A 48-byte SNTP server reply with the given header and transmit time. */
std::vector<std::uint8_t> sntpReply(std::uint8_t header, std::uint8_t stratum,
                                    std::chrono::system_clock::time_point tx)
{
    std::vector<std::uint8_t> reply(48, 0);
    reply[0] = header;
    reply[1] = stratum;
    const auto unix = std::chrono::duration_cast<std::chrono::milliseconds>(
        tx.time_since_epoch());
    const std::uint32_t seconds =
        static_cast<std::uint32_t>(unix.count() / 1000) + 2208988800U;
    const std::uint32_t fraction = static_cast<std::uint32_t>(
        static_cast<double>(unix.count() % 1000) / 1000.0 *
        hmc_time_sync::ntpFractionScale);
    for (std::size_t i = 0; i < 4; ++i)
    {
        reply[40 + i] = static_cast<std::uint8_t>(seconds >> (24U - 8U * i));
        reply[44 + i] = static_cast<std::uint8_t>(fraction >> (24U - 8U * i));
    }
    return reply;
}
} // namespace

// NetworkProtocol parsing

TEST(HmcTimeSyncParse, NtpEnabledWithNestedOem)
{
    auto info = parsed(
        R"({"Id":"NetworkProtocol","NTP":{"ProtocolEnabled":true,)"
        R"("NTPServers":["172.31.13.241"],"Oem":{"Nvidia":{"A":1}}}})");
    EXPECT_TRUE(info.present);
    EXPECT_TRUE(info.enabled);
    EXPECT_TRUE(info.hasServers);
    EXPECT_EQ(info.servers, std::vector<std::string>{bmcLink});
}

TEST(HmcTimeSyncParse, NtpDisabledWithEmptyList)
{
    auto info =
        parsed(R"({"NTP":{"ProtocolEnabled":false,"NTPServers":[],"Oem":{}}})");
    EXPECT_TRUE(info.present);
    EXPECT_FALSE(info.enabled);
    EXPECT_TRUE(info.hasServers);
    EXPECT_TRUE(info.servers.empty());
}

TEST(HmcTimeSyncParse, WhitespaceAndMemberOrderDoNotMatter)
{
    auto info = parsed(
        "{\n  \"NTP\": {\n    \"NTPServers\": [ \"10.0.0.1\" ],\n"
        "    \"ProtocolEnabled\": true\n  }\n}\n");
    EXPECT_TRUE(info.enabled);
    EXPECT_EQ(info.servers, std::vector<std::string>{"10.0.0.1"});
}

TEST(HmcTimeSyncParse, NtpObjectAbsentOrNotAnObject)
{
    auto info = parsed(R"({"Id":"NetworkProtocol","HTTPS":{}})");
    EXPECT_FALSE(info.present);
    EXPECT_FALSE(info.enabled);
    EXPECT_FALSE(info.hasServers);

    EXPECT_FALSE(parsed(R"({"NTP":null})").present);
}

TEST(HmcTimeSyncParse, ProtocolEnabledMissingOrNonBooleanIsDisabled)
{
    EXPECT_FALSE(parsed(R"({"NTP":{"NTPServers":[]}})").enabled);
    EXPECT_FALSE(parsed(R"({"NTP":{"ProtocolEnabled":"true"}})").enabled);
}

TEST(HmcTimeSyncParse, NonStringServerEntriesAreSkipped)
{
    auto info =
        parsed(R"({"NTP":{"ProtocolEnabled":true,"NTPServers":[null,7]}})");
    EXPECT_TRUE(info.hasServers);
    EXPECT_TRUE(info.servers.empty());
}

TEST(HmcTimeSyncParse, UnparseableBodyIsNullopt)
{
    EXPECT_FALSE(parseNetworkProtocol("").has_value());
    EXPECT_FALSE(
        parseNetworkProtocol(R"({"NTP":{"ProtocolEnabled":)").has_value());
    EXPECT_FALSE(parseNetworkProtocol("<html>502</html>").has_value());
    EXPECT_FALSE(parseNetworkProtocol("[1,2]").has_value());
}

// Manager DateTime parsing

TEST(HmcTimeSyncParse, ManagerDateTime)
{
    EXPECT_EQ(
        parseManagerDateTime(
            R"({"Id":"HGX_BMC_0","DateTime":"2026-11-12T09:15:42+00:00"})"),
        "2026-11-12T09:15:42+00:00");
    EXPECT_FALSE(parseManagerDateTime(R"({"Id":"HGX_BMC_0"})").has_value());
    EXPECT_FALSE(parseManagerDateTime(R"({"DateTime":12})").has_value());
    EXPECT_FALSE(parseManagerDateTime("not json").has_value());
}

// ISO-8601

TEST(HmcTimeSyncParse, Iso8601RoundTrip)
{
    const auto withMs = timeOf("2026-11-12T09:15:42.731+00:00");
    EXPECT_EQ(formatIso8601Ms(withMs), "2026-11-12T09:15:42.731+00:00");

    const auto whole = timeOf("2026-11-12T09:15:42+00:00");
    EXPECT_EQ(withMs - whole, 731ms);
    EXPECT_EQ(formatIso8601Ms(whole), "2026-11-12T09:15:42.000+00:00");
}

TEST(HmcTimeSyncParse, Iso8601ZoneForms)
{
    const auto utc = timeOf("2026-11-12T09:15:42Z");
    EXPECT_EQ(timeOf("2026-11-12T14:45:42+05:30"), utc);
    EXPECT_EQ(timeOf("2026-11-12T04:15:42-05:00"), utc);
    EXPECT_EQ(timeOf("2026-11-12T09:15:42.7310001Z") - utc, 731ms);
    EXPECT_EQ(std::chrono::system_clock::to_time_t(utc), 1794474942);
}

TEST(HmcTimeSyncParse, Iso8601Rejects)
{
    EXPECT_FALSE(parseIso8601("").has_value());
    EXPECT_FALSE(parseIso8601("2026-11-12T09:15:42").has_value());
    EXPECT_FALSE(parseIso8601("2026-11-12T09:15:42.+00:00").has_value());
    EXPECT_FALSE(parseIso8601("2026-11-12T09:15:42+0000").has_value());
    EXPECT_FALSE(parseIso8601("2026-11-12T09:15:42+00:00x").has_value());
    EXPECT_FALSE(parseIso8601("12 Nov 2026").has_value());
}

// Decision: the firmware table of TIME_SYNC_DESIGN.md section 7a

TEST(HmcTimeSyncDecide, NewBmcNewHmcAlreadyTracking)
{
    // row 1: BMC serves NTP, HMC follows it, list exact: nothing to do
    EXPECT_EQ(decide(run(true, ntp(true, {bmcLink}))), Action::keepNtp);
    // NTP control present but no server list exposed: nothing to repair
    EXPECT_EQ(decide(run(true, ntp(true, {}, false))), Action::keepNtp);
}

TEST(HmcTimeSyncDecide, NewBmcNewHmcStillManual)
{
    // row 1 at first contact (HMC boots Manual, decision 6.12)
    EXPECT_EQ(decide(run(true, ntp(false, {}))), Action::enableNtp);
    EXPECT_EQ(decide(run(true, ntp(false, {bmcLink}))), Action::enableNtp);
    // the NTP path never looks at the DateTime offset
    EXPECT_EQ(decide(run(true, ntp(false, {bmcLink}), 10s)), Action::enableNtp);
}

TEST(HmcTimeSyncDecide, NewBmcNewHmcServerListEnforced)
{
    // list must be exactly [bmcLink]: tamper, empty, superset, wrong entry
    EXPECT_EQ(decide(run(true, ntp(true, {"10.0.0.1", bmcLink}))),
              Action::setNtpServers);
    EXPECT_EQ(decide(run(true, ntp(true, {}))), Action::setNtpServers);
    EXPECT_EQ(decide(run(true, ntp(true, {bmcLink, bmcLink}))),
              Action::setNtpServers);
    EXPECT_EQ(decide(run(true, ntp(true, {"172.31.13.241.example.com"}))),
              Action::setNtpServers);
    // and never writes DateTime even when the offset looks large
    EXPECT_EQ(decide(run(true, ntp(true, {bmcLink}), 10s)), Action::keepNtp);
}

TEST(HmcTimeSyncDecide, NewBmcOldHmcWithoutNtpControl)
{
    // row 2: no NTP object; push path, drift-gated
    NtpInfo none;
    EXPECT_EQ(decide(run(true, none)), Action::needHmcDateTime);
    EXPECT_EQ(decide(run(true, none, 0ms)), Action::withinBound);
    EXPECT_EQ(decide(run(true, none, 1999ms)), Action::withinBound);
    EXPECT_EQ(decide(run(true, none, -1999ms)), Action::withinBound);
    EXPECT_EQ(decide(run(true, none, 2000ms)), Action::pushDateTime);
    EXPECT_EQ(decide(run(true, none, -2000ms)), Action::pushDateTime);
    EXPECT_EQ(decide(run(true, none, 5s)), Action::pushDateTime);
}

TEST(HmcTimeSyncDecide, BmcWithoutServerHmcManual)
{
    // row 3 and row 5 seen from a BMC that serves no NTP (probe failed):
    // the HMC has NTP control but is in Manual; the legacy push applies
    EXPECT_EQ(decide(run(false, ntp(false, {}))), Action::needHmcDateTime);
    EXPECT_EQ(decide(run(false, ntp(false, {}), 500ms)), Action::withinBound);
    EXPECT_EQ(decide(run(false, ntp(false, {}), -3s)), Action::pushDateTime);
    // no server and no NTP control either
    EXPECT_EQ(decide(run(false, NtpInfo{}, 3s)), Action::pushDateTime);
}

TEST(HmcTimeSyncDecide, GuardHmcTrackingButServerAbsentThisRun)
{
    // row 4 and the guard: HMC in NTP mode, probe failed: never step a
    // tracking clock, whatever the offset says
    EXPECT_EQ(decide(run(false, ntp(true, {bmcLink}))), Action::holdUnserved);
    EXPECT_EQ(decide(run(false, ntp(true, {bmcLink}), 10s)),
              Action::holdUnserved);
    EXPECT_EQ(decide(run(false, ntp(true, {"10.0.0.1"}))),
              Action::holdUnserved);
}

// Self-probe reply validation

TEST(HmcTimeSyncProbe, SntpReply)
{
    const auto now = std::chrono::system_clock::now();
    // LI=0, VN=4, mode 4 (server), stratum 10 as chronyd's local stratum
    EXPECT_TRUE(sntpReplyUsable(sntpReply(0x24, 10, now), now));
    EXPECT_TRUE(sntpReplyUsable(sntpReply(0x24, 1, now + 900ms), now));
    EXPECT_TRUE(sntpReplyUsable(sntpReply(0x24, 15, now - 900ms), now));
    // LI=3: unsynchronized
    EXPECT_FALSE(sntpReplyUsable(sntpReply(0xE4, 10, now), now));
    // stratum 0 (kiss-o'-death) and 16 (unsynchronized)
    EXPECT_FALSE(sntpReplyUsable(sntpReply(0x24, 0, now), now));
    EXPECT_FALSE(sntpReplyUsable(sntpReply(0x24, 16, now), now));
    // not a server reply
    EXPECT_FALSE(sntpReplyUsable(sntpReply(0x23, 10, now), now));
    // server time more than 1 s off the local clock
    EXPECT_FALSE(sntpReplyUsable(sntpReply(0x24, 10, now + 1100ms), now));
    EXPECT_FALSE(sntpReplyUsable(sntpReply(0x24, 10, now - 1100ms), now));
    // zero transmit timestamp
    std::vector<std::uint8_t> zero(48, 0);
    zero[0] = 0x24;
    zero[1] = 10;
    EXPECT_FALSE(sntpReplyUsable(zero, now));
    // short packet
    EXPECT_FALSE(sntpReplyUsable(std::vector<std::uint8_t>(47, 0x24), now));
}
