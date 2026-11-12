// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.
/**
 * The pure part of hmc-time-sync: reading the HMC's Redfish bodies, the
 * ISO-8601 conversions and the per-run decision. Header-only and free of
 * I/O so the unit test can include it.
 */
#pragma once

#include <nlohmann/json.hpp>

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace hmc_time_sync
{

/** What a NetworkProtocol body says about the manager's NTP client. */
struct NtpInfo
{
    bool present = false;             // the body carries an NTP object
    bool enabled = false;             // NTP.ProtocolEnabled is true
    bool hasServers = false;          // NTP.NTPServers is an array
    std::vector<std::string> servers; // string entries of NTP.NTPServers
};

/**
 * Parse a Managers/<id>/NetworkProtocol body.
 *
 * Returns nullopt when the body is not a JSON object (truncated or
 * non-JSON response), so the caller can retry instead of acting on it.
 * An NTP member that is missing or not an object yields present=false.
 * ProtocolEnabled counts as enabled only when it is the boolean true;
 * NTPServers counts only when it is an array, non-string entries are
 * skipped. Other members (for example a nested Oem object) are ignored.
 */
inline std::optional<NtpInfo> parseNetworkProtocol(const std::string& body)
{
    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (json.is_discarded() || !json.is_object())
    {
        return std::nullopt;
    }

    NtpInfo info;
    const auto ntp = json.find("NTP");
    if (ntp == json.end() || !ntp->is_object())
    {
        return info;
    }
    info.present = true;

    const auto enabled = ntp->find("ProtocolEnabled");
    info.enabled = enabled != ntp->end() && enabled->is_boolean() &&
                   enabled->get<bool>();

    const auto servers = ntp->find("NTPServers");
    if (servers != ntp->end() && servers->is_array())
    {
        info.hasServers = true;
        for (const auto& entry : *servers)
        {
            if (entry.is_string())
            {
                info.servers.push_back(entry.get<std::string>());
            }
        }
    }
    return info;
}

/**
 * The DateTime member of a Managers/<id> body, or nullopt when the body is
 * not a JSON object or carries no string DateTime.
 */
inline std::optional<std::string> parseManagerDateTime(const std::string& body)
{
    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (json.is_discarded() || !json.is_object())
    {
        return std::nullopt;
    }
    const auto dateTime = json.find("DateTime");
    if (dateTime == json.end() || !dateTime->is_string())
    {
        return std::nullopt;
    }
    return dateTime->get<std::string>();
}

/**
 * Parse an ISO-8601 date-time as Redfish writes it:
 * YYYY-MM-DDTHH:MM:SS[.fraction](Z|+HH:MM|-HH:MM). The fraction may have
 * any number of digits; it is kept to the millisecond. Returns nullopt on
 * any other shape.
 */
inline std::optional<std::chrono::system_clock::time_point> parseIso8601(
    const std::string& text)
{
    std::tm tm{};
    std::istringstream in(text);
    in >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (in.fail())
    {
        return std::nullopt;
    }

    std::chrono::milliseconds fraction{0};
    if (in.peek() == '.')
    {
        in.get();
        std::string digits;
        while (std::isdigit(in.peek()) != 0)
        {
            digits.push_back(static_cast<char>(in.get()));
        }
        if (digits.empty())
        {
            return std::nullopt;
        }
        digits.resize(3, '0');
        fraction = std::chrono::milliseconds(std::stoi(digits));
    }

    std::chrono::minutes zone{0};
    const int sign = in.get();
    if (sign == '+' || sign == '-')
    {
        int hours = 0;
        int minutes = 0;
        char colon = 0;
        in >> std::setw(2) >> hours >> colon >> std::setw(2) >> minutes;
        if (in.fail() || colon != ':' || hours > 23 || minutes > 59)
        {
            return std::nullopt;
        }
        zone = std::chrono::minutes(hours * 60 + minutes);
        if (sign == '-')
        {
            zone = -zone;
        }
    }
    else if (sign != 'Z')
    {
        return std::nullopt;
    }
    if (in.peek() != std::istringstream::traits_type::eof())
    {
        return std::nullopt;
    }

    const std::time_t utc = timegm(&tm);
    if (utc == static_cast<std::time_t>(-1))
    {
        return std::nullopt;
    }
    return std::chrono::system_clock::from_time_t(utc) + fraction - zone;
}

/**
 * Format a time point as UTC ISO-8601 with milliseconds, the form the HMC
 * accepts for DateTime: 2026-11-12T09:15:42.731+00:00.
 */
inline std::string formatIso8601Ms(std::chrono::system_clock::time_point tp)
{
    const auto whole = std::chrono::floor<std::chrono::seconds>(tp);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(tp - whole);
    const std::time_t t = std::chrono::system_clock::to_time_t(whole);
    std::tm tm{};
    gmtime_r(&t, &tm);
    std::ostringstream out;
    out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S") << '.' << std::setfill('0')
        << std::setw(3) << ms.count() << "+00:00";
    return out.str();
}

/** The one thing a run does to the HMC, chosen by decide(). */
enum class Action
{
    keepNtp,         // HMC in NTP mode, served by this BMC, list exact
    enableNtp,       // HMC has NTP control and this BMC serves NTP; turn it on
    setNtpServers,   // HMC in NTP mode, served, server list is not [link]
    holdUnserved,    // HMC in NTP mode but this BMC serves no NTP: do nothing
    needHmcDateTime, // push path; the caller must read the HMC's DateTime
    pushDateTime,    // push path; the HMC is 2 s or more off this BMC
    withinBound,     // push path; the HMC is within 2 s, nothing to write
};

/** Everything decide() looks at; gathered by the caller from the HMC. */
struct Inputs
{
    bool probeOk = false;    // this BMC answered an SNTP request on the link
    NtpInfo ntp;             // present=false when the HMC has no NTP control
    std::string linkAddress; // this BMC's address on the link to the HMC
    std::optional<std::chrono::milliseconds> hmcOffset; // HMC minus BMC
};

/**
 * Choose the run's action from what the HMC and the self-probe said.
 *
 * NTP path (the HMC exposes NTP control and this BMC serves NTP): turn NTP
 * on when it is off, otherwise make the server list exactly [link], and
 * never write DateTime. Guard: an HMC already tracking NTP while this BMC
 * does not serve it this run is left alone; stepping a tracking clock is
 * worse than waiting for the server. Push path (no NTP control, or NTP off
 * and no server here): write DateTime only when the HMC is 2 s or more off
 * this BMC, so a healthy HMC is never stepped.
 */
inline Action decide(const Inputs& in)
{
    constexpr std::chrono::milliseconds pushThreshold{2000};

    if (in.ntp.present && in.probeOk)
    {
        if (!in.ntp.enabled)
        {
            return Action::enableNtp;
        }
        const bool listExact = in.ntp.servers.size() == 1 &&
                               in.ntp.servers.front() == in.linkAddress;
        if (in.ntp.hasServers && !listExact)
        {
            return Action::setNtpServers;
        }
        return Action::keepNtp;
    }
    if (in.ntp.present && in.ntp.enabled)
    {
        return Action::holdUnserved;
    }
    if (!in.hmcOffset)
    {
        return Action::needHmcDateTime;
    }
    if (std::chrono::abs(*in.hmcOffset) >= pushThreshold)
    {
        return Action::pushDateTime;
    }
    return Action::withinBound;
}

/** 2^32: scale of the 32-bit NTP fraction field (encode and decode). */
inline constexpr double ntpFractionScale = 4294967296.0;

/**
 * Validate a 48-byte SNTP reply from this BMC's own server (RFC 4330):
 * leap indicator not 3 (unsynchronized), stratum 1..15, non-zero transmit
 * timestamp and that timestamp within 1 s of localNow. Returns false for a
 * short or malformed packet.
 */
inline bool sntpReplyUsable(const std::vector<std::uint8_t>& reply,
                            std::chrono::system_clock::time_point localNow)
{
    constexpr std::size_t packetSize = 48;
    constexpr std::size_t transmitOffset = 40;
    constexpr std::uint32_t ntpToUnixEpoch = 2208988800U; // 1900 -> 1970
    constexpr auto maxSelfOffset = std::chrono::seconds(1);

    if (reply.size() < packetSize)
    {
        return false;
    }
    const auto header = static_cast<unsigned>(reply[0]);
    const unsigned leap = header >> 6U;
    const unsigned mode = header & 0x7U;
    const std::uint8_t stratum = reply[1];
    if (leap == 3U || mode != 4U || stratum == 0U || stratum > 15U)
    {
        return false;
    }
    std::uint32_t seconds = 0;
    std::uint32_t fraction = 0;
    for (std::size_t i = 0; i < 4; ++i)
    {
        seconds = (seconds << 8U) |
                  static_cast<std::uint32_t>(reply[transmitOffset + i]);
        fraction = (fraction << 8U) |
                   static_cast<std::uint32_t>(reply[transmitOffset + 4 + i]);
    }
    if (seconds == 0U && fraction == 0U)
    {
        return false;
    }
    const double serverUnix =
        static_cast<double>(seconds) - static_cast<double>(ntpToUnixEpoch) +
        static_cast<double>(fraction) / ntpFractionScale;
    const double localUnix =
        std::chrono::duration<double>(localNow.time_since_epoch()).count();
    return std::fabs(serverUnix - localUnix) <
           std::chrono::duration<double>(maxSelfOffset).count();
}

} // namespace hmc_time_sync
