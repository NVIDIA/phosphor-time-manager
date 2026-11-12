// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.
/**
 * hmc-time-sync: keep the attached HMC's clock aligned to this BMC.
 *
 * Compiled in when -Dhmc-time-sync=enabled. The HMC address comes from
 * -Dhmc-time-sync-host (default 172.31.13.251). Everything else is decided
 * at run time, so one build serves every BMC with an HMC:
 *
 *  1. GET the HMC's Managers/HGX_BMC_0/NetworkProtocol. The address this
 *     BMC used on the connected socket is the link address the HMC must
 *     use as its NTP server.
 *  2. Self-probe: one SNTP request to that address, port 123. It passes
 *     only when a synchronized server (this BMC's chronyd) answers within
 *     1 s of the local clock.
 *  3. decide() (hmc_time_sync_parse.hpp) picks the action:
 *     - NTP control present and probe passed: switch the HMC to NTP when
 *       it is off, keep NTPServers exactly [link address], never write
 *       DateTime.
 *     - HMC already in NTP mode but the probe failed this run: do nothing;
 *       a tracking clock is never stepped.
 *     - otherwise (no NTP control, or NTP off and no server here): the
 *       legacy contract, a DateTime write with millisecond resolution,
 *       and only when the HMC is 2 s or more off this BMC.
 *
 * Logs on state change only: the last outcome is kept under /run, so a
 * steady state costs one debug line per run. Transport failures are retried
 * inside the run for 150 s (an HMC answers Redfish 75 to 95 s after its USB
 * link returns); the exit code is always 0 and the timer and the
 * link device unit bring the next run.
 *
 * vHMC (the HMC function as a container on the BMC chip, design D4): there
 * is no reliable Redfish marker to recognize it. The container shares the
 * BMC clock, so its DateTime is always within the 2 s bound and the push
 * path writes nothing; the vHMC image must not install this tool.
 */

#include "hmc_time_sync_parse.hpp"

#include <curl/curl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <phosphor-logging/lg2.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace
{

using hmc_time_sync::Action;
using hmc_time_sync::decide;
using hmc_time_sync::formatIso8601Ms;
using hmc_time_sync::Inputs;
using hmc_time_sync::NtpInfo;
using hmc_time_sync::parseIso8601;
using hmc_time_sync::parseManagerDateTime;
using hmc_time_sync::parseNetworkProtocol;
using hmc_time_sync::sntpReplyUsable;

/** A time budget; every retry checks it before sleeping. */
class Deadline
{
  public:
    /** Start a budget of the given length from now. */
    explicit Deadline(std::chrono::seconds budget) :
        end(std::chrono::steady_clock::now() + budget)
    {}

    /**
     * Sleep for the delay if it fits in the remaining budget. Returns false
     * without sleeping when it does not, so the caller stops retrying.
     */
    bool sleepFor(std::chrono::seconds delay) const
    {
        const auto now = std::chrono::steady_clock::now();
        if (now + delay >= end)
        {
            return false;
        }
        std::this_thread::sleep_for(delay);
        return true;
    }

  private:
    std::chrono::steady_clock::time_point end;
};

/** Result of one HTTP request to the HMC. */
struct HttpResult
{
    bool transportOk = false; // the request reached the HMC and got a status
    long code = 0;            // HTTP status when transportOk
    std::string body;         // response body when transportOk
    std::string localIp;      // this BMC's address on the connected socket

    /** True on HTTP 2xx. */
    bool ok() const
    {
        return transportOk && code >= 200 && code < 300;
    }
};

/** curl write callback: append the response body to a std::string. */
std::size_t collectWrite(char* buf, std::size_t size, std::size_t nmemb,
                         void* userdata)
{
    auto* out = static_cast<std::string*>(userdata);
    out->append(buf, size * nmemb);
    return size * nmemb;
}

/** curl_easy_setopt with the variadic call confined to one place. */
template <typename T>
void setOption(CURL* curl, CURLoption option, T value)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    curl_easy_setopt(curl, option, value);
}

/** curl_easy_getinfo with the variadic call confined to one place. */
template <typename T>
void getInfo(CURL* curl, CURLINFO info, T* value)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    curl_easy_getinfo(curl, info, value);
}

/** The HMC's Redfish URL for a path below the service root. */
std::string hmcUrl(const std::string& path)
{
    constexpr const char* hmcHost = HMC_TIME_SYNC_HOST;
    return std::string("http://") + hmcHost + "/redfish/v1" + path;
}

/**
 * One HTTP request to the HMC over plain http on the in-tray link; method
 * is "GET" or "PATCH" (body used for PATCH). Transport failures are logged
 * at debug; the caller decides whether to retry.
 */
HttpResult request(const std::string& url, const char* method,
                   const std::string& body = {},
                   std::chrono::seconds timeout = std::chrono::seconds(5))
{
    constexpr long connectTimeoutSec = 2;

    HttpResult result;
    CURL* curl = curl_easy_init();
    if (curl == nullptr)
    {
        lg2::error("hmc-time-sync: curl_easy_init failed");
        return result;
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");

    setOption(curl, CURLOPT_URL, url.c_str());
    setOption(curl, CURLOPT_CUSTOMREQUEST, method);
    if (!body.empty())
    {
        setOption(curl, CURLOPT_POSTFIELDS, body.c_str());
    }
    setOption(curl, CURLOPT_HTTPHEADER, headers);
    setOption(curl, CURLOPT_CONNECTTIMEOUT, connectTimeoutSec);
    setOption(curl, CURLOPT_TIMEOUT, static_cast<long>(timeout.count()));
    setOption(curl, CURLOPT_NOSIGNAL, 1L);
    setOption(curl, CURLOPT_WRITEFUNCTION, collectWrite);
    setOption(curl, CURLOPT_WRITEDATA, &result.body);

    const CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK)
    {
        result.transportOk = true;
        getInfo(curl, CURLINFO_RESPONSE_CODE, &result.code);
        char* localIp = nullptr;
        getInfo(curl, CURLINFO_LOCAL_IP, &localIp);
        if (localIp != nullptr)
        {
            result.localIp = localIp;
        }
    }
    else
    {
        lg2::debug("hmc-time-sync: {METHOD} {URL}: {ERR}", "METHOD", method,
                   "URL", url, "ERR", curl_easy_strerror(res));
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return result;
}

/**
 * Self-probe: ask the NTP server at address:123 (this BMC's own chronyd on
 * the link) for the time, a few short tries. True only when a reply passes
 * sntpReplyUsable(): synchronized, stratum 1..15, within 1 s of our clock.
 */
bool probeOwnNtpServer(const std::string& address)
{
    constexpr std::size_t tries = 3;
    constexpr std::size_t packetSize = 48;
    constexpr std::uint8_t clientHeader = 0x23; // LI 0, VN 4, mode 3
    const timeval replyTimeout{.tv_sec = 1, .tv_usec = 0};

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    addrinfo* list = nullptr;
    if (getaddrinfo(address.c_str(), "123", &hints, &list) != 0 ||
        list == nullptr)
    {
        lg2::debug("hmc-time-sync: probe: cannot resolve {ADDR}", "ADDR",
                   address);
        return false;
    }
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addr(
        list, &freeaddrinfo);

    const int fd = socket(addr->ai_family, addr->ai_socktype, 0);
    if (fd < 0)
    {
        lg2::debug("hmc-time-sync: probe: socket failed");
        return false;
    }
    bool usable = false;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &replyTimeout,
                   sizeof(replyTimeout)) == 0 &&
        connect(fd, addr->ai_addr, addr->ai_addrlen) == 0)
    {
        for (std::size_t attempt = 0; attempt < tries && !usable; ++attempt)
        {
            std::array<std::uint8_t, packetSize> packet{};
            packet[0] = clientHeader;
            if (send(fd, packet.data(), packet.size(), 0) !=
                static_cast<ssize_t>(packet.size()))
            {
                continue;
            }
            std::vector<std::uint8_t> reply(packetSize, 0);
            const ssize_t got = recv(fd, reply.data(), reply.size(), 0);
            if (got < 0)
            {
                continue;
            }
            reply.resize(static_cast<std::size_t>(got));
            usable = sntpReplyUsable(reply, std::chrono::system_clock::now());
        }
    }
    close(fd);
    lg2::debug("hmc-time-sync: probe of {ADDR}:123 {RESULT}", "ADDR", address,
               "RESULT", std::string(usable ? "passed" : "failed"));
    return usable;
}

/** What the first GET of the HMC's NetworkProtocol established. */
struct NetworkProtocolRead
{
    enum class Status
    {
        ok,           // body parsed; info says whether NTP control exists
        noNtpControl, // HTTP 404: an HMC without the NTP surface
        hmcError,     // another non-2xx status: the HMC's problem this run
        unreachable,  // no HTTP status before the deadline
    };
    Status status = Status::unreachable;
    long code = 0;
    NtpInfo info;
    std::string linkAddress;
};

/**
 * GET NetworkProtocol, retrying transport failures (and non-JSON bodies
 * from a bmcweb still starting) every 5 s until the deadline. An HTTP
 * status other than 2xx ends the attempt at once: 404 means no NTP control,
 * anything else is reported as the HMC's error.
 */
NetworkProtocolRead readNetworkProtocol(const Deadline& deadline)
{
    constexpr auto retryDelay = std::chrono::seconds(5);
    const std::string url = hmcUrl("/Managers/HGX_BMC_0/NetworkProtocol");

    NetworkProtocolRead out;
    while (true)
    {
        const HttpResult get = request(url, "GET");
        if (get.transportOk)
        {
            out.code = get.code;
            out.linkAddress = get.localIp;
            if (get.ok())
            {
                const std::optional<NtpInfo> info =
                    parseNetworkProtocol(get.body);
                if (info)
                {
                    out.status = NetworkProtocolRead::Status::ok;
                    out.info = *info;
                    return out;
                }
                lg2::debug("hmc-time-sync: NetworkProtocol body is not a "
                           "JSON object; retrying");
            }
            else
            {
                out.status = get.code == 404
                                 ? NetworkProtocolRead::Status::noNtpControl
                                 : NetworkProtocolRead::Status::hmcError;
                return out;
            }
        }
        if (!deadline.sleepFor(retryDelay))
        {
            out.status = NetworkProtocolRead::Status::unreachable;
            return out;
        }
    }
}

/**
 * PATCH NTP.ProtocolEnabled=true and read back until the HMC reports NTP
 * on. The HMC restarts its time client inside the PATCH (5 to 8 s on the
 * VR-NVL pair), hence the long timeout and the two verify reads. On success
 * `after` holds the verified state.
 */
bool enableNtp(NtpInfo& after)
{
    constexpr auto patchTimeout = std::chrono::seconds(20);
    constexpr std::array<std::chrono::seconds, 2> verifyDelays = {
        std::chrono::seconds(3), std::chrono::seconds(5)};
    const std::string url = hmcUrl("/Managers/HGX_BMC_0/NetworkProtocol");

    const HttpResult patch = request(
        url, "PATCH", R"({"NTP":{"ProtocolEnabled":true}})", patchTimeout);
    if (patch.transportOk && !patch.ok())
    {
        lg2::debug("hmc-time-sync: NTP enable PATCH: HTTP {CODE}", "CODE",
                   patch.code);
    }
    for (const auto delay : verifyDelays)
    {
        std::this_thread::sleep_for(delay);
        const HttpResult verify = request(url, "GET");
        if (!verify.ok())
        {
            continue;
        }
        const std::optional<NtpInfo> info = parseNetworkProtocol(verify.body);
        if (info && info->present && info->enabled)
        {
            after = *info;
            return true;
        }
    }
    return false;
}

/** PATCH NTP.NTPServers to exactly [address]. True on HTTP 2xx. */
bool setNtpServers(const std::string& address)
{
    const std::string body =
        std::string(R"({"NTP":{"NTPServers":[")") + address + R"("]}})";
    return request(hmcUrl("/Managers/HGX_BMC_0/NetworkProtocol"), "PATCH", body)
        .ok();
}

/**
 * GET the HMC's DateTime and return HMC minus BMC. Nullopt when the GET
 * fails, with the HTTP status (0 for transport) stored in `code`.
 */
std::optional<std::chrono::milliseconds> readHmcOffset(long& code)
{
    const HttpResult get = request(hmcUrl("/Managers/HGX_BMC_0"), "GET");
    const auto bmcNow = std::chrono::system_clock::now();
    code = get.transportOk ? get.code : 0;
    if (!get.ok())
    {
        return std::nullopt;
    }
    const std::optional<std::string> text = parseManagerDateTime(get.body);
    if (!text)
    {
        lg2::debug("hmc-time-sync: Managers body carries no DateTime");
        return std::nullopt;
    }
    const auto hmcTime = parseIso8601(*text);
    if (!hmcTime)
    {
        lg2::debug("hmc-time-sync: DateTime '{TEXT}' not ISO-8601", "TEXT",
                   *text);
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        *hmcTime - bmcNow);
}

/** PATCH this BMC's clock, with milliseconds, as the HMC's DateTime. */
HttpResult pushDateTime(std::string& sent)
{
    sent = formatIso8601Ms(std::chrono::system_clock::now());
    return request(hmcUrl("/Managers/HGX_BMC_0"), "PATCH",
                   R"({"DateTime":")" + sent + R"("})");
}

/** One run's outcome: a short key for the state file and the message. */
struct Outcome
{
    std::string key;
    bool good = false;
    std::string text;
};

/**
 * Log the outcome on state change only and remember it under /run (tmpfs,
 * so a reboot starts afresh): error when a bad state is entered, info when
 * a good one is entered, debug while nothing changed.
 */
void recordOutcome(const Outcome& outcome)
{
    const std::filesystem::path stateFile = "/run/hmc-time-sync/state";

    std::string last;
    {
        std::ifstream in(stateFile);
        std::getline(in, last);
    }
    if (last == outcome.key)
    {
        lg2::debug("hmc-time-sync: {TEXT}", "TEXT", outcome.text);
        return;
    }
    if (outcome.good)
    {
        lg2::info("hmc-time-sync: {TEXT}", "TEXT", outcome.text);
    }
    else
    {
        lg2::error("hmc-time-sync: {TEXT}", "TEXT", outcome.text);
    }
    std::error_code ec;
    std::filesystem::create_directories(stateFile.parent_path(), ec);
    std::ofstream out(stateFile, std::ios::trunc);
    out << outcome.key << '\n';
    if (!out)
    {
        lg2::debug("hmc-time-sync: cannot write {FILE}", "FILE",
                   stateFile.string());
    }
}

/** The NTP path's steady state, after any enable or list repair. */
Outcome ntpTracking(const std::string& linkAddress)
{
    return Outcome{"ntp-tracking", true,
                   "HMC in NTP mode following " + linkAddress};
}

/** Keep NTPServers exactly [linkAddress]; the outcome says whether it is. */
Outcome enforceServers(const NtpInfo& info, const std::string& linkAddress)
{
    const bool exact = info.servers.size() == 1 &&
                       info.servers.front() == linkAddress;
    if (!info.hasServers || exact)
    {
        return ntpTracking(linkAddress);
    }
    std::string was;
    for (const auto& server : info.servers)
    {
        was += (was.empty() ? "" : ",") + server;
    }
    if (!setNtpServers(linkAddress))
    {
        return Outcome{"ntp-servers-refused", false,
                       "HMC refused NTPServers=[" + linkAddress +
                           "] (list is [" + was + "])"};
    }
    lg2::info("hmc-time-sync: HMC NTPServers rewritten to [{ADDR}] (was "
              "[{WAS}])",
              "ADDR", linkAddress, "WAS", was);
    return ntpTracking(linkAddress);
}

/** The push path for an offset at or beyond the bound. */
Outcome pushPath(const Inputs& in, long dateTimeCode)
{
    const bool noNtpControl = !in.ntp.present;
    const std::string why =
        noNtpControl ? "HMC without NTP control" : "no NTP server here";
    const auto offsetMs =
        in.hmcOffset.value_or(std::chrono::milliseconds(0)).count();

    std::string sent;
    const HttpResult patch = pushDateTime(sent);
    if (patch.ok())
    {
        lg2::info("hmc-time-sync: pushed DateTime {SENT} to the HMC ({WHY}; "
                  "it was {OFFSET} ms off)",
                  "SENT", sent, "WHY", why, "OFFSET", offsetMs);
        return Outcome{"push-path", true,
                       why + ": DateTime push applied when 2 s or more off"};
    }
    if (patch.transportOk && patch.code == 400 && noNtpControl)
    {
        return Outcome{
            "push-refused-ntp-mode", false,
            "HMC refused the DateTime write with HTTP 400 although it "
            "exposes no NTP control: the HMC was left in NTP mode by earlier "
            "firmware. Recovery: on the HMC set TimeSyncMethod to Manual "
            "(busctl set-property xyz.openbmc_project.Settings "
            "/xyz/openbmc_project/time/sync_method "
            "xyz.openbmc_project.Time.Synchronization TimeSyncMethod s "
            "xyz.openbmc_project.Time.Synchronization.Method.Manual) or "
            "reflash the HMC"};
    }
    const long code = patch.transportOk ? patch.code : 0;
    return Outcome{"push-failed-" + std::to_string(code), false,
                   "DateTime push to the HMC failed (HTTP " +
                       std::to_string(code) + ", GET was HTTP " +
                       std::to_string(dateTimeCode) + "); the timer retries"};
}

/** Carry out the decided action and return the run's outcome. */
Outcome act(Action action, const Inputs& in, long dateTimeCode)
{
    switch (action)
    {
        case Action::keepNtp:
            return ntpTracking(in.linkAddress);

        case Action::enableNtp:
        {
            NtpInfo after;
            if (!enableNtp(after))
            {
                return Outcome{"ntp-enable-failed", false,
                               "HMC did not enter NTP mode after the PATCH; "
                               "the timer retries"};
            }
            lg2::info("hmc-time-sync: switched the HMC to NTP mode toward "
                      "{ADDR}",
                      "ADDR", in.linkAddress);
            return enforceServers(after, in.linkAddress);
        }

        case Action::setNtpServers:
            return enforceServers(in.ntp, in.linkAddress);

        case Action::holdUnserved:
            return Outcome{
                "ntp-unserved", false,
                "HMC is in NTP mode but no NTP server answered on " +
                    in.linkAddress +
                    ":123 this run (is hmc-ntp-server running?); leaving "
                    "the HMC clock alone"};

        case Action::withinBound:
            return Outcome{
                "push-path-idle", true,
                std::string(in.ntp.present ? "no NTP server here"
                                           : "HMC without NTP control") +
                    "; the HMC clock is within 2 s of this BMC, nothing "
                    "written (a DateTime write happens only at 2 s or more)"};

        case Action::pushDateTime:
            return pushPath(in, dateTimeCode);

        case Action::needHmcDateTime:
            break;
    }
    return Outcome{"internal", false, "no action chosen"};
}

/** curl_global_init/cleanup around the run. */
class CurlGlobal
{
  public:
    CurlGlobal()
    {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    }
    ~CurlGlobal()
    {
        curl_global_cleanup();
    }
    CurlGlobal(const CurlGlobal&) = delete;
    CurlGlobal& operator=(const CurlGlobal&) = delete;
    CurlGlobal(CurlGlobal&&) = delete;
    CurlGlobal& operator=(CurlGlobal&&) = delete;
};

} // namespace

/**
 * One run: read the HMC, probe our own server, decide, act, record. Always
 * returns 0 and finishes inside the unit's TimeoutStartSec of 240 s: the
 * retries to reach the HMC stop after 150 s, and the longest path after that
 * (probe 3 s, enable PATCH 20 s, two verify reads, one list PATCH) stays
 * under 50 s with every request bounded by its curl timeout.
 */
int main()
{
    constexpr auto reachBudget = std::chrono::seconds(150);

    const CurlGlobal curlGlobal;
    const Deadline deadline(reachBudget);

    const NetworkProtocolRead np = readNetworkProtocol(deadline);
    if (np.status == NetworkProtocolRead::Status::unreachable)
    {
        recordOutcome(Outcome{"hmc-unreachable", false,
                              "HMC not reachable over Redfish within the "
                              "run; the timer retries"});
        return 0;
    }
    if (np.status == NetworkProtocolRead::Status::hmcError)
    {
        // The HMC is up but could not answer NetworkProtocol (5xx, 401, ...):
        // its NTP state is unknown, so neither path is safe. Nothing is
        // written; the next run (timer or link return) tries again.
        recordOutcome(
            Outcome{"hmc-http-error-" + std::to_string(np.code), false,
                    "HMC answered NetworkProtocol with HTTP " +
                        std::to_string(np.code) +
                        "; NTP state unknown, nothing written this run"});
        return 0;
    }

    Inputs in;
    in.linkAddress = np.linkAddress;
    in.ntp = np.status == NetworkProtocolRead::Status::ok ? np.info : NtpInfo{};
    in.probeOk = !in.linkAddress.empty() && probeOwnNtpServer(in.linkAddress);

    Action action = decide(in);
    long dateTimeCode = 0;
    if (action == Action::needHmcDateTime)
    {
        in.hmcOffset = readHmcOffset(dateTimeCode);
        if (!in.hmcOffset)
        {
            recordOutcome(Outcome{
                "hmc-http-error-" + std::to_string(dateTimeCode), false,
                "HMC answered the Managers DateTime read with HTTP " +
                    std::to_string(dateTimeCode) + " (NetworkProtocol " +
                    std::to_string(np.code) + "); nothing written this run"});
            return 0;
        }
        action = decide(in);
    }

    recordOutcome(act(action, in, dateTimeCode));
    return 0;
}
