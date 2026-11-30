///////////////////////////////////////////////////////////////////////////////////////////////////
/// @file   device_session.cpp
/// @author CereLink Development Team
/// @date   2025-01-15
///
/// @brief  Minimal UDP socket wrapper for device communication
///
/// Provides only socket operations - no threads, no callbacks, no statistics, no parsing.
/// All orchestration logic has been moved to SdkSession (cbsdk_v2).
///
///////////////////////////////////////////////////////////////////////////////////////////////////

// Platform headers MUST be included first (before cbproto)
#include "platform_first.h"

#ifdef _WIN32
    #include <mmsystem.h>
    #pragma comment(lib, "iphlpapi.lib")
    typedef int socklen_t;
    #define INVALID_SOCKET_VALUE INVALID_SOCKET
    #define SOCKET_ERROR_VALUE SOCKET_ERROR
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>
    #include <ifaddrs.h>
    #ifdef __APPLE__
        #include <net/if.h>
        #include <mach/mach_time.h>
    #endif
    #ifdef __linux__
        #include <time.h>
        #include <linux/net_tstamp.h>
        #include <linux/errqueue.h>
    #endif
    #define CBDEV_KERNEL_RX_TIMESTAMPS 1
    typedef int SOCKET;
    typedef struct sockaddr SOCKADDR;
    typedef struct sockaddr_in SOCKADDR_IN;
    #define INVALID_SOCKET_VALUE -1
    #define SOCKET_ERROR_VALUE -1
#endif

#include "device_session_impl.h"
#include "sample_reorder.h"
#include "cbdev/clock_sync.h"
#include <cbproto/cbproto.h>
#include <cbproto/config.h>
#include <cbproto/gemini.h>
#include <cbproto/packet_translator.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <algorithm>  // for std::remove
#include <cctype>     // for std::tolower
#include <functional> // for std::function
#include <numeric>    // for std::gcd
#include <thread>
#include <atomic>
#include <vector>

namespace {
#ifdef CBDEV_KERNEL_RX_TIMESTAMPS
#ifdef __linux__
    /// Convert a CLOCK_REALTIME kernel timestamp to std::chrono::steady_clock
    /// using a bracketed clock-pair read (narrowest of 3 tries) so thread
    /// preemption between the two clock reads cannot corrupt t1/t4.
    std::optional<std::chrono::steady_clock::time_point> realtimeToSteady(const timespec& stamp) {
        int64_t best_span = INT64_MAX;
        int64_t best_rt_ns = 0;
        std::chrono::steady_clock::time_point best_steady{};
        for (int i = 0; i < 3; ++i) {
            timespec rt0{}, rt1{};
            clock_gettime(CLOCK_REALTIME, &rt0);
            const auto st = std::chrono::steady_clock::now();
            clock_gettime(CLOCK_REALTIME, &rt1);
            const int64_t ns0 = static_cast<int64_t>(rt0.tv_sec) * 1'000'000'000LL + rt0.tv_nsec;
            const int64_t ns1 = static_cast<int64_t>(rt1.tv_sec) * 1'000'000'000LL + rt1.tv_nsec;
            const int64_t span = ns1 - ns0;
            if (span >= 0 && span < best_span) {
                best_span = span;
                best_rt_ns = ns0 + span / 2;
                best_steady = st;
            }
        }
        if (best_span == INT64_MAX)
            return std::nullopt;
        const int64_t stamp_ns =
            static_cast<int64_t>(stamp.tv_sec) * 1'000'000'000LL + stamp.tv_nsec;
        const int64_t age_ns = best_rt_ns - stamp_ns;
        // A CLOCK_REALTIME step between the stamp and now corrupts the age.
        if (age_ns < -1'000'000 || age_ns > 1'000'000'000)
            return std::nullopt;
        return best_steady - std::chrono::nanoseconds(age_ns);
    }
#endif

    /// Receive time of a datagram from the kernel's timestamp of its arrival,
    /// or nullopt if the message carries none.  The kernel stamps it before
    /// the receive thread wakes, so this excludes the scheduling delay that a
    /// user-space read adds (~0.1 ms on a Raspberry Pi 5).
    std::optional<std::chrono::steady_clock::time_point> kernelRecvTime(msghdr& msg) {
        for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET)
                continue;
#ifdef __linux__
            if (c->cmsg_type == SCM_TIMESTAMPING) {
                scm_timestamping ts{};
                std::memcpy(&ts, CMSG_DATA(c), sizeof(ts));
                if (ts.ts[0].tv_sec != 0 || ts.ts[0].tv_nsec != 0)
                    return realtimeToSteady(ts.ts[0]);
                continue;
            }
            if (c->cmsg_type == SCM_TIMESTAMPNS) {
                timespec stamp{};  // CLOCK_REALTIME
                std::memcpy(&stamp, CMSG_DATA(c), sizeof(stamp));
                return realtimeToSteady(stamp);
            }
            continue;
#else
            if (c->cmsg_type != SCM_TIMESTAMP_MONOTONIC)
                continue;
            uint64_t stamp = 0;  // mach_absolute_time()
            std::memcpy(&stamp, CMSG_DATA(c), sizeof(stamp));
            static const mach_timebase_info_data_t timebase = [] {
                mach_timebase_info_data_t tb{};
                mach_timebase_info(&tb);
                return tb;
            }();
            const int64_t age_ns =
                (static_cast<int64_t>(mach_absolute_time()) - static_cast<int64_t>(stamp)) *
                timebase.numer / timebase.denom;
            if (age_ns < 0 || age_ns > 1'000'000'000)
                return std::nullopt;
            return std::chrono::steady_clock::now() - std::chrono::nanoseconds(age_ns);
#endif
        }
        return std::nullopt;
    }
#endif

    // Platform-specific socket close function
    inline void closeSocket(SOCKET sock) {
#ifdef _WIN32
        closesocket(sock);
#else
        ::close(sock);
#endif
    }

    /// @brief Block until @p deadline, accurately below one millisecond
    ///
    /// std::this_thread::sleep_for is documented to sleep at least the
    /// requested duration, but MinGW does not honour that below ~1 ms: it
    /// returns immediately (measured, g++ 15.2.0: 40 x sleep_for(200us) took
    /// 0 ms, 40 x sleep_for(500us) took 0 ms).  Configuration pacing asks for
    /// 200 us, so it silently did nothing in those builds.  Sleeping a whole
    /// millisecond instead is no answer either — Windows' default timer
    /// granularity rounds that up to ~15.6 ms (40 x sleep_for(1ms) took
    /// 616 ms), which would stretch a 256-channel configuration to seconds.
    ///
    /// So sleep only whole milliseconds, and yield for the sub-millisecond
    /// remainder.  Yielding keeps the CPU available to the receiving process:
    /// a pure busy-wait starves nPlayServer on a shared CI runner, preventing
    /// it from draining the very buffer this pacing protects.
    inline void waitUntil(const std::chrono::steady_clock::time_point deadline) {
        for (;;) {
            const auto remaining = deadline - std::chrono::steady_clock::now();
            if (remaining <= std::chrono::steady_clock::duration::zero()) {
                return;
            }
            if (remaining >= std::chrono::milliseconds(2)) {
                // Leave a millisecond to absorb the timer's coarse granularity,
                // then close the gap by yielding.
                std::this_thread::sleep_for(remaining - std::chrono::milliseconds(1));
            } else {
                std::this_thread::yield();
            }
        }
    }

    /// steady_clock just before and just after the most recent sendto() on this thread.  The
    /// datagram leaves somewhere in between: on macOS sendto() itself takes 20-50 us.
    thread_local std::chrono::steady_clock::time_point t_sendto_before{}, t_sendto_after{};
}

namespace cbdev {

///////////////////////////////////////////////////////////////////////////////////////////////////
// Platform-Specific Helpers
///////////////////////////////////////////////////////////////////////////////////////////////////

#ifdef __APPLE__
/// Helper function to find the interface index for a given IP address (macOS only)
/// This is used with IP_BOUND_IF to ensure packets are routed via the correct interface
static unsigned int GetInterfaceIndexForIP(const char* ip_address) {
    if (ip_address == nullptr || std::strlen(ip_address) == 0)
        return 0;

    struct ifaddrs *ifaddr;
    unsigned int if_index = 0;

    if (getifaddrs(&ifaddr) == -1)
        return 0;

    // Convert the IP address to compare
    struct in_addr target_addr;
    if (inet_pton(AF_INET, ip_address, &target_addr) != 1) {
        freeifaddrs(ifaddr);
        return 0;
    }

    // Walk through linked list to find matching interface
    for (const struct ifaddrs *ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr)
            continue;

        if (ifa->ifa_addr->sa_family == AF_INET) {
            auto *addr_in = reinterpret_cast<struct sockaddr_in *>(ifa->ifa_addr);
            if (addr_in->sin_addr.s_addr == target_addr.s_addr) {
                if_index = if_nametoindex(ifa->ifa_name);
                break;
            }
        }
    }

    freeifaddrs(ifaddr);
    return if_index;
}
#endif

///////////////////////////////////////////////////////////////////////////////////////////////////
// ConnectionParams Implementation
///////////////////////////////////////////////////////////////////////////////////////////////////

ConnectionParams ConnectionParams::forDevice(DeviceType type) {
    ConnectionParams conn_params;
    conn_params.type = type;

    switch (type) {
        case DeviceType::LEGACY_NSP:
            // Legacy NSP: different ports for send/recv
            conn_params.device_address = ConnectionDefaults::LEGACY_NSP_ADDRESS;
            conn_params.client_address = "";  // Auto-detect
            conn_params.recv_port = ConnectionDefaults::LEGACY_NSP_RECV_PORT;
            conn_params.send_port = ConnectionDefaults::LEGACY_NSP_SEND_PORT;
            break;

        case DeviceType::NSP:
            // Gemini NSP: same port for both send & recv
            conn_params.device_address = ConnectionDefaults::NSP_ADDRESS;
            conn_params.client_address = "";  // Auto-detect
            conn_params.recv_port = ConnectionDefaults::NSP_PORT;
            conn_params.send_port = ConnectionDefaults::NSP_PORT;
            break;

        case DeviceType::HUB1:
            // Gemini Hub1: same port for both send & recv
            conn_params.device_address = ConnectionDefaults::HUB1_ADDRESS;
            conn_params.client_address = "";  // Auto-detect
            conn_params.recv_port = ConnectionDefaults::HUB1_PORT;
            conn_params.send_port = ConnectionDefaults::HUB1_PORT;
            break;

        case DeviceType::HUB2:
            // Gemini Hub2: same port for both send & recv
            conn_params.device_address = ConnectionDefaults::HUB2_ADDRESS;
            conn_params.client_address = "";  // Auto-detect
            conn_params.recv_port = ConnectionDefaults::HUB2_PORT;
            conn_params.send_port = ConnectionDefaults::HUB2_PORT;
            break;

        case DeviceType::HUB3:
            // Gemini Hub3: same port for both send & recv
            conn_params.device_address = ConnectionDefaults::HUB3_ADDRESS;
            conn_params.client_address = "";  // Auto-detect
            conn_params.recv_port = ConnectionDefaults::HUB3_PORT;
            conn_params.send_port = ConnectionDefaults::HUB3_PORT;
            break;

        case DeviceType::NPLAY:
            // nPlayServer: loopback, different ports for send/recv
            conn_params.device_address = ConnectionDefaults::NPLAY_ADDRESS;
            conn_params.client_address = "";  // Auto-detect
            conn_params.recv_port = ConnectionDefaults::LEGACY_NSP_RECV_PORT;
            conn_params.send_port = ConnectionDefaults::LEGACY_NSP_SEND_PORT;
            break;

        case DeviceType::CUSTOM:
            // User must set addresses manually
            break;
    }

    return conn_params;
}

ConnectionParams ConnectionParams::custom(const std::string& device_addr,
                                  const std::string& client_addr,
                                  const uint16_t recv_port,
                                  const uint16_t send_port) {
    ConnectionParams config;
    config.type = DeviceType::CUSTOM;
    config.device_address = device_addr;
    config.client_address = client_addr;
    config.recv_port = recv_port;
    config.send_port = send_port;
    return config;
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// DeviceSession::Impl - Minimal Socket-Only Implementation
///////////////////////////////////////////////////////////////////////////////////////////////////

struct DeviceSession::Impl {
    ConnectionParams config;
    SOCKET socket = INVALID_SOCKET_VALUE;
    SOCKADDR_IN recv_addr{};  // Address we bind to (client side)
    SOCKADDR_IN send_addr{};  // Address we send to (device side)
    bool connected = false;

    // Device configuration (from REQCONFIGALL)
    cbproto::DeviceConfig device_config{};

    // Wire protocol for OUTBOUND packets. PROTOCOL_CURRENT means send as-is;
    // a legacy value makes sendPacket() down-translate. Set by protocol
    // wrappers via setSendProtocol() so config helpers reach legacy firmware.
    ProtocolVersion send_protocol = ProtocolVersion::PROTOCOL_CURRENT;

    // Outbound pacing for configuration packets. A device's UDP receive buffer
    // can be as small as ~8 KB (~8 CHANINFO packets); a caller that sends many
    // per-channel setChannelConfig() packets back-to-back (e.g. clearing LNC /
    // spike processing on every channel) can overrun it, dropping packets —
    // including a following runlevel sync barrier, which then times out. We
    // enforce a minimum gap between consecutive configuration-channel sends so
    // bursts drain at a rate the device can sustain. Isolated sends (the gap
    // has already elapsed) and data packets are unaffected.
    std::chrono::steady_clock::time_point last_config_send{};
    std::mutex config_send_mutex;

    // Timestamp conversion for non-Gemini devices
    // Gemini devices, our primary use case, send timestamps in nanoseconds; default to true.
    // Non-Gemini (i.e. NPlay and Legacy NSP) send sample counts.
    // Determined from PROCREP ident field: if ident contains "gemini", timestamps are nanoseconds.
    // PROCREP may be received several seconds after device start.
    bool timestamps_are_nanoseconds = true;
    uint64_t ts_convert_num = 1;  // Numerator of reduced (1e9/sysfreq) fraction
    uint64_t ts_convert_den = 1;  // Denominator of reduced (1e9/sysfreq) fraction

    // Clock synchronization
    ClockSync clock_sync;
    std::chrono::steady_clock::time_point last_recv_timestamp{};
    struct PendingClockProbe {
        std::chrono::steady_clock::time_point t1_local;
        bool active = false;
        bool timesync = false;      // a cbPKT_TIMESYNC request (else an nPlay echo)
        uint32_t id = 0;            // TIMESYNC: id and t1_client_tx to match the reply
        uint64_t t1_echo = 0;
#ifdef __linux__
        bool has_tx_ts_id = false;
        uint32_t tx_ts_id = 0;      // SOF_TIMESTAMPING_OPT_ID for matching MSG_ERRQUEUE TX stamp
#endif
    };
#ifdef __linux__
    bool use_so_timestamping = false;
    uint32_t tx_ts_next_id = 0;     // guarded by clock_probe_mutex
#endif
    PendingClockProbe pending_clock_probe;
    std::mutex clock_probe_mutex;
    // Which probe the device answers.  Unknown: try cbPKT_TIMESYNC; firmware without it echoes
    // the request without TIME_VALID (or ignores it), and the nPlay echo is used from then on.
    // CBSDK_CLOCK_PROBE=nplay|timesync forces one.  Guarded by clock_probe_mutex.
    enum class ProbeKind { Unknown, TimeSync, NPlay };
    ProbeKind probe_kind = ProbeKind::Unknown;
    int timesync_unanswered = 0;
    uint32_t timesync_next_id = 1;
    std::optional<uint32_t> phc_step_count;
    static constexpr int kTimeSyncMaxUnanswered = 5;

    // Start of the REQCONFIGALL burst in flight (epoch when none); guarded by
    // clock_probe_mutex. The device answers with >1000 packets in a few ms, and
    // a probe reply queued behind them measures that backlog, not the path.
    std::chrono::steady_clock::time_point config_burst_since{};
    // Fallback for a lost terminating SYSREP, so probing can't stall forever.
    static constexpr auto kConfigBurstMaxAge = std::chrono::seconds(1);

    void beginConfigBurst() {
        std::lock_guard<std::mutex> lock(clock_probe_mutex);
        config_burst_since = std::chrono::steady_clock::now();
        pending_clock_probe.active = false;  // its reply would land behind the burst
    }

    // General response waiting mechanism
    struct PendingResponse {
        std::function<bool(const cbPKT_HEADER*)> matcher;
        std::condition_variable cv;
        std::mutex mutex;
        size_t expected_count = 1;  // How many packets we expect
        size_t received_count = 0;  // How many we've received so far
    };
    std::vector<std::shared_ptr<PendingResponse>> pending_responses;
    std::mutex pending_mutex;

    // Callback registration
    struct CallbackRegistration {
        CallbackHandle handle;
        ReceiveCallback callback;
    };
    struct DatagramCallbackRegistration {
        CallbackHandle handle;
        DatagramCompleteCallback callback;
    };
    std::vector<CallbackRegistration> receive_callbacks;
    std::vector<DatagramCallbackRegistration> datagram_callbacks;
    std::mutex callback_mutex;
    std::atomic<bool> has_callbacks{false};  // Fast-path skip when no callbacks registered
    CallbackHandle next_callback_handle = 1;  // 0 is reserved for "invalid"

    // Protocol monitor — dropped packet detection.
    //
    // The device reports, in each cbPKT_SYSPROTOCOLMONITOR, how many packets it
    // sent since the previous one.  Comparing that to our own count per
    // interval is NOT a loss measurement: a packet sent just before the monitor
    // can be reassembled just after it, which shows up as a shortfall in one
    // interval and an exactly matching surplus in the next.  Measured against
    // Gemini hubs, that boundary straddling alone produced a steady stream of
    // "dropped N packets" reports while the running totals agreed exactly.
    //
    // So track the running balance instead: accumulate sent and received across
    // all intervals and report the cumulative difference.  Straddled packets
    // cancel out on the next interval; genuine loss does not.
    uint32_t pkts_since_monitor = 0;       // Packets counted since last SYSPROTOCOLMONITOR
    bool first_monitor_seen = false;        // Skip comparison until first baseline is established
    uint64_t sent_total = 0;                // Device-reported packets sent, all intervals
    uint64_t recv_total = 0;                // Packets we counted over the same intervals
    uint64_t reported_lost = 0;             // Cumulative loss already reported
    std::chrono::steady_clock::time_point last_drop_log_time{};

    // Receive thread state
    std::thread receive_thread;
    std::atomic<bool> receive_thread_running{false};
    std::atomic<bool> receive_thread_stop_requested{false};

    // Platform-specific state
    #ifdef _WIN32
    bool wsa_initialized = false;
    #endif

    void stopReceiveThreadInternal() {
        if (receive_thread_running.load()) {
            receive_thread_stop_requested.store(true);
            if (receive_thread.joinable()) {
                receive_thread.join();
            }
            receive_thread_running.store(false);
            receive_thread_stop_requested.store(false);
        }
    }

    ~Impl() {
        // Stop receive thread before closing socket
        stopReceiveThreadInternal();

        if (socket != INVALID_SOCKET_VALUE) {
            closeSocket(socket);
        }

#ifdef _WIN32
        if (wsa_initialized) {
            WSACleanup();
        }
#endif
    }
};

///////////////////////////////////////////////////////////////////////////////////////////////////
/// ResponseWaiter::Impl - PImpl pattern to hide internal details
///////////////////////////////////////////////////////////////////////////////////////////////////
struct DeviceSession::ResponseWaiter::Impl {
    std::shared_ptr<DeviceSession::Impl::PendingResponse> response;
    DeviceSession* session;

    Impl(std::shared_ptr<DeviceSession::Impl::PendingResponse> resp, DeviceSession* sess)
        : response(std::move(resp)), session(sess) {}
};

///////////////////////////////////////////////////////////////////////////////////////////////////
// DeviceSession Implementation
///////////////////////////////////////////////////////////////////////////////////////////////////

DeviceSession::DeviceSession(DeviceSession&&) noexcept = default;
DeviceSession& DeviceSession::operator=(DeviceSession&&) noexcept = default;

DeviceSession::~DeviceSession() {
    close();
}

Result<DeviceSession> DeviceSession::create(const ConnectionParams& config) {
    DeviceSession session;
    session.m_impl = std::make_unique<Impl>();
    session.m_impl->config = config;

    // LEGACY_NSP is known to use sample-count timestamps (never Gemini).
    // For other types, we default to true and let PROCREP confirm.
    if (config.type == DeviceType::LEGACY_NSP) {
        session.m_impl->timestamps_are_nanoseconds = false;
    }

    // Auto-detect client address if not specified
    if (session.m_impl->config.client_address.empty()) {
        session.m_impl->config.client_address = detectClientAddress(session.m_impl->config.type);
    }

#ifdef _WIN32
    // Initialize Winsock 2.2
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        return Result<DeviceSession>::error("Failed to initialize Winsock");
    }
    session.m_impl->wsa_initialized = true;
#endif

    // Create UDP socket
#ifdef _WIN32
    // Without WSA_FLAG_OVERLAPPED, SO_RCVTIMEO never takes effect and the
    // receive thread's blocking recvfrom() stalls sends from other threads.
    // https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsasocketa
    session.m_impl->socket = WSASocket(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_OVERLAPPED);
#else
    session.m_impl->socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#endif

    if (session.m_impl->socket == INVALID_SOCKET_VALUE) {
        return Result<DeviceSession>::error("Failed to create socket");
    }

    // Set socket options
    int opt_one = 1;

    if (config.broadcast) {
        if (setsockopt(session.m_impl->socket, SOL_SOCKET, SO_BROADCAST,
                      (char*)&opt_one, sizeof(opt_one)) != 0) {
            return Result<DeviceSession>::error("Failed to set SO_BROADCAST");
        }
    }

    // Share the port, so a session can run alongside Central on the same PC
    // (#213).  On Windows, Central binds the instrument-network address (e.g.
    // 192.168.137.199) without SO_REUSEADDR, while this socket binds the
    // wildcard address (see the client-address note at bind() below); Windows
    // permits that pair in either start order, provided both processes run in
    // the same logon session.  A session started over SSH, as a service, or as
    // another user makes Central's later bind fail, and Central then crashes
    // (see below); Central first still works.  The devices broadcast
    // everything -- samples, config replies, replies to either program's
    // requests -- so both sockets receive the full stream.  Verified on
    // Central 7.7 and 7.8 at 256 ch x 30 kHz per hub: no lost samples on either
    // side, config changes from either side seen by the other within ~50 ms.
    //
    // (#212 tried SO_EXCLUSIVEADDRUSE instead, so Central could not take a
    // device a session owned.  Central 7.6-7.8 then crashes on launch: its
    // Gemini startup NULLs an instrument whose bind failed without marking the
    // slot absent, and its timer dereferences it.)
    if (setsockopt(session.m_impl->socket, SOL_SOCKET, SO_REUSEADDR,
                  (char*)&opt_one, sizeof(opt_one)) != 0) {
        return Result<DeviceSession>::error("Failed to set SO_REUSEADDR");
    }

#ifdef CBDEV_KERNEL_RX_TIMESTAMPS
    // Best effort: without kernel timestamps, receive times come from user space.
#ifdef __linux__
    int ts_flags = SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE |
                   SOF_TIMESTAMPING_OPT_TSONLY | SOF_TIMESTAMPING_OPT_ID;
    if (setsockopt(session.m_impl->socket, SOL_SOCKET, SO_TIMESTAMPING,
                   &ts_flags, sizeof(ts_flags)) == 0) {
        session.m_impl->use_so_timestamping = true;
    } else {
        setsockopt(session.m_impl->socket, SOL_SOCKET, SO_TIMESTAMPNS, &opt_one, sizeof(opt_one));
    }
#else
    setsockopt(session.m_impl->socket, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &opt_one, sizeof(opt_one));
#endif
#endif

    // Set receive buffer size
    if (config.recv_buffer_size > 0) {
        int buffer_size = config.recv_buffer_size;
        if (setsockopt(session.m_impl->socket, SOL_SOCKET, SO_RCVBUF,
                      (char*)&buffer_size, sizeof(buffer_size)) != 0) {
            return Result<DeviceSession>::error("Failed to set receive buffer size");
        }

        // Verify buffer size was set
        socklen_t opt_len = sizeof(int);
        if (getsockopt(session.m_impl->socket, SOL_SOCKET, SO_RCVBUF,
                      (char*)&buffer_size, &opt_len) != 0) {
            return Result<DeviceSession>::error("Failed to verify receive buffer size");
        }

#ifdef __linux__
        // Linux returns double the requested size
        buffer_size /= 2;
#endif

        if (buffer_size < config.recv_buffer_size) {
            return Result<DeviceSession>::error(
                "Receive buffer size too small (got " + std::to_string(buffer_size) +
                ", requested " + std::to_string(config.recv_buffer_size) + ")");
        }
    }

    // Set send buffer size (if specified)
    if (config.send_buffer_size > 0) {
        int buffer_size = config.send_buffer_size;
        if (setsockopt(session.m_impl->socket, SOL_SOCKET, SO_SNDBUF,
                      (char*)&buffer_size, sizeof(buffer_size)) != 0) {
            return Result<DeviceSession>::error("Failed to set send buffer size");
        }
    }

    // Set non-blocking mode
    if (config.non_blocking) {
#ifdef _WIN32
        u_long arg_val = 1;
        if (ioctlsocket(session.m_impl->socket, FIONBIO, &arg_val) == SOCKET_ERROR_VALUE) {
#else
        if (fcntl(session.m_impl->socket, F_SETFL, O_NONBLOCK) != 0) {
#endif
            return Result<DeviceSession>::error("Failed to set non-blocking mode");
        }
    } else {
        // For blocking sockets, set a receive timeout so the receive thread
        // can periodically check its stop flag and shut down cleanly.
#ifdef _WIN32
        DWORD timeout_ms = 250;
        setsockopt(session.m_impl->socket, SOL_SOCKET, SO_RCVTIMEO,
                   (const char*)&timeout_ms, sizeof(timeout_ms));
#else
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 250000;  // 250ms
        setsockopt(session.m_impl->socket, SOL_SOCKET, SO_RCVTIMEO,
                   (const char*)&tv, sizeof(tv));
#endif
    }

    // Bind to client address and receive port.
    //
    // Note this reads the CALLER's client address, not the auto-detected one
    // stored in m_impl->config above: when none was given, the socket binds
    // the wildcard address.  On Windows that is what lets a session coexist
    // with Central, which holds the specific instrument-network address -- a
    // second bind of that same address fails (WSAEACCES, as in #210), but the
    // wildcard bind does not.  A custom specific client address therefore
    // cannot share the port with a running Central.  (On Linux the detected
    // address would be the subnet broadcast address, which receives only
    // broadcasts; the wildcard receives everything.)
    std::memset(&session.m_impl->recv_addr, 0, sizeof(session.m_impl->recv_addr));
    session.m_impl->recv_addr.sin_family = AF_INET;
    session.m_impl->recv_addr.sin_port = htons(config.recv_port);

    if (config.client_address == "0.0.0.0" || config.client_address.empty()) {
        session.m_impl->recv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        session.m_impl->recv_addr.sin_addr.s_addr = inet_addr(config.client_address.c_str());
    }

#ifdef __APPLE__
    session.m_impl->recv_addr.sin_len = sizeof(session.m_impl->recv_addr);
#endif

    if (bind(session.m_impl->socket, reinterpret_cast<SOCKADDR *>(&session.m_impl->recv_addr),
            sizeof(session.m_impl->recv_addr)) != 0) {
        char bound_ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &session.m_impl->recv_addr.sin_addr, bound_ip, sizeof(bound_ip));
#ifdef _WIN32
        // Winsock reports through WSAGetLastError, not errno.
        const int bind_error = WSAGetLastError();
        const std::string reason = " (winsock err " + std::to_string(bind_error) +
            (bind_error == WSAEADDRINUSE || bind_error == WSAEACCES
                 ? " - port already in use, e.g. by Central or another CereLink session)"
                 : ")");
#else
        const int bind_error = errno;  // Capture errno immediately
        const std::string reason = " (errno: " + std::to_string(bind_error) + " - " +
            std::strerror(bind_error) + ")";
#endif
        return Result<DeviceSession>::error("Failed to bind socket to " +
            std::string(bound_ip) + ":" + std::to_string(config.recv_port) + reason);
    }

    // Set up send address (device side)
    std::memset(&session.m_impl->send_addr, 0, sizeof(session.m_impl->send_addr));
    session.m_impl->send_addr.sin_family = AF_INET;
    session.m_impl->send_addr.sin_port = htons(config.send_port);
    session.m_impl->send_addr.sin_addr.s_addr = inet_addr(config.device_address.c_str());

#ifdef __APPLE__
    session.m_impl->send_addr.sin_len = sizeof(session.m_impl->send_addr);

    // macOS multi-interface routing fix: Bind socket to specific interface if using
    // a specific IP address (not INADDR_ANY)
    if (!config.client_address.empty() &&
        config.client_address != "0.0.0.0" &&
        session.m_impl->recv_addr.sin_addr.s_addr != htonl(INADDR_ANY)) {

        const unsigned int if_index = GetInterfaceIndexForIP(config.client_address.c_str());
        if (if_index > 0) {
            // Best effort - don't fail if this doesn't work
            setsockopt(session.m_impl->socket, IPPROTO_IP, IP_BOUND_IF,
                      &if_index, sizeof(if_index));
        }
    }
#endif

    session.m_impl->connected = true;
    return Result<DeviceSession>::ok(std::move(session));
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// IDeviceSession Implementation
///////////////////////////////////////////////////////////////////////////////////////////////////

Result<int> DeviceSession::receivePacketsRaw(void* buffer, const size_t buffer_size) {
    if (!m_impl || !m_impl->connected) {
        return Result<int>::error("Device not connected");
    }

    // Receive UDP datagram into provided buffer (non-blocking).
    // Use recvfrom to capture the sender address so we can discard datagrams
    // from other devices sharing the same port (e.g. NPLAY and HUB1 both use 51002).
    SOCKADDR_IN sender_addr{};
#ifdef CBDEV_KERNEL_RX_TIMESTAMPS
    iovec iov{buffer, buffer_size};
    alignas(cmsghdr) char ctrl[128];  // room for SCM_TIMESTAMPING / SCM_TIMESTAMP_MONOTONIC
    msghdr msg{};
    msg.msg_name = &sender_addr;
    msg.msg_namelen = sizeof(sender_addr);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof(ctrl);
    const int bytes_recv = static_cast<int>(recvmsg(m_impl->socket, &msg, 0));
#else
    socklen_t addr_len = sizeof(sender_addr);
    const int bytes_recv = recvfrom(m_impl->socket, (char*)buffer, buffer_size, 0,
                              reinterpret_cast<SOCKADDR*>(&sender_addr), &addr_len);
#endif

    if (bytes_recv == SOCKET_ERROR_VALUE) {
        #ifdef _WIN32
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT) {
            return Result<int>::ok(0);  // No data available (non-blocking or timeout)
        }
        return Result<int>::error("recv failed: " + std::to_string(err));
        #else
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return Result<int>::ok(0);  // No data available (non-blocking or timeout)
        }
        return Result<int>::error("recv failed: " + std::string(strerror(errno)));
        #endif
    }

    // Discard datagrams from unexpected sources.
    if (bytes_recv > 0 &&
        sender_addr.sin_addr.s_addr != m_impl->send_addr.sin_addr.s_addr) {
        return Result<int>::ok(0);
    }

    // Capture host timestamp as early as possible after accepting a datagram.
    if (bytes_recv > 0) {
#ifdef CBDEV_KERNEL_RX_TIMESTAMPS
        const auto kernel_time = kernelRecvTime(msg);
        m_impl->last_recv_timestamp = kernel_time ? *kernel_time : std::chrono::steady_clock::now();
#else
        m_impl->last_recv_timestamp = std::chrono::steady_clock::now();
#endif
    }

    return Result<int>::ok(bytes_recv);
}

Result<int> DeviceSession::receivePackets(void* buffer, const size_t buffer_size) {
    // Receive packets from device
    auto result = receivePacketsRaw(buffer, buffer_size);

    if (result.isOk() && result.value() > 0) {
        // TODO: Update statistics

        // Update configuration from received packets (if any)
        updateConfigFromBuffer(buffer, result.value());

        // Convert timestamps from sample counts to nanoseconds for non-Gemini devices.
        // The flag is set when PROCREP is processed in updateConfigFromBuffer above.
        convertHeaderTimestampsToNs(buffer, static_cast<size_t>(result.value()));
    }

    return result;
}

void DeviceSession::presetTickTimestamps(const uint32_t tick_hz) {
    if (tick_hz == 0) {
        return;
    }
    m_impl->timestamps_are_nanoseconds = false;
    const uint64_t g = std::gcd(uint64_t(1000000000), uint64_t(tick_hz));
    m_impl->ts_convert_num = 1000000000 / g;
    m_impl->ts_convert_den = tick_hz / g;
}

void DeviceSession::convertHeaderTimestampsToNs(void* buffer, const size_t bytes) {
    // Gemini devices already report nanoseconds, and until PROCREP/SYSREP (or
    // presetTickTimestamps) have established sysfreq there is no factor to apply.
    if (m_impl->timestamps_are_nanoseconds || m_impl->ts_convert_den <= 1) {
        return;
    }

    auto* bytes_ptr = static_cast<uint8_t*>(buffer);
    size_t offset = 0;
    while (offset + cbPKT_HEADER_SIZE <= bytes) {
        auto* header = reinterpret_cast<cbPKT_HEADER*>(bytes_ptr + offset);
        const size_t packet_size = cbPKT_HEADER_SIZE + (header->dlen * 4);
        if (offset + packet_size > bytes) break;

        header->time = deviceTimestampToNs(
            header->time, m_impl->timestamps_are_nanoseconds,
            m_impl->ts_convert_num, m_impl->ts_convert_den);

        offset += packet_size;
    }
}

void DeviceSession::setSendProtocol(ProtocolVersion version) {
    if (m_impl) {
        m_impl->send_protocol = version;
    }
}

Result<void> DeviceSession::sendPacket(const cbPKT_GENERIC& pkt) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }

    // Every REQCONFIGALL passes here, including those relayed from shmem.
    if (pkt.cbpkt_header.type == cbPKTTYPE_REQCONFIGALL &&
        (pkt.cbpkt_header.chid & cbPKTCHAN_CONFIGURATION) == cbPKTCHAN_CONFIGURATION) {
        m_impl->beginConfigBurst();
    }

    // Pace bursts of configuration packets so they drain at a rate the device
    // can sustain (see Impl::last_config_send). Only configuration-channel
    // packets are throttled; streaming/data sends, clock probes (already
    // cadence-limited and sent on the receive thread), and isolated config
    // sends incur no delay.
    const bool is_clock_probe =
        pkt.cbpkt_header.type == cbPKTTYPE_TIMESYNCSET ||
        (pkt.cbpkt_header.type == cbPKTTYPE_NPLAYSET &&
         reinterpret_cast<const cbPKT_NPLAY&>(pkt).mode == 0xFFFF);
    if (!is_clock_probe &&
        (pkt.cbpkt_header.chid & cbPKTCHAN_CONFIGURATION) == cbPKTCHAN_CONFIGURATION) {
        std::lock_guard<std::mutex> pace_lock(m_impl->config_send_mutex);
        constexpr auto kConfigSendMinInterval = std::chrono::microseconds(200);
        if (m_impl->last_config_send.time_since_epoch().count() != 0) {
            // waitUntil rather than sleep_for: the gap is sub-millisecond, and
            // sleep_for does not sleep at all below ~1 ms on MinGW, which left
            // this throttle inert in those builds.  See waitUntil().
            waitUntil(m_impl->last_config_send + kConfigSendMinInterval);
        }
        m_impl->last_config_send = std::chrono::steady_clock::now();
    }

    // Legacy device: down-translate the current-format packet to the device's
    // wire protocol. This is the single choke point for outbound translation:
    // the high-level config helpers (setChannelConfig, setSystemRunLevelSync,
    // …) all funnel through sendPacket()/sendPackets(), so routing translation
    // here makes them work even when this session is wrapped by a protocol
    // translator that delegates those helpers to us.
    if (m_impl->send_protocol != ProtocolVersion::PROTOCOL_CURRENT &&
        m_impl->send_protocol != ProtocolVersion::UNKNOWN) {
        return sendTranslated(pkt);
    }

    // Non-Gemini: convert nanosecond timestamp back to device clock ticks.
    // This is the inverse of the ticks→ns conversion in receivePackets().
    if (!m_impl->timestamps_are_nanoseconds && m_impl->ts_convert_den > 1 &&
        pkt.cbpkt_header.time != 0) {
        cbPKT_GENERIC converted = pkt;
        converted.cbpkt_header.time =
            pkt.cbpkt_header.time * m_impl->ts_convert_den / m_impl->ts_convert_num;
        const size_t packet_size = cbPKT_HEADER_SIZE + (converted.cbpkt_header.dlen * 4);
        return sendRaw(&converted, packet_size);
    }

    // Calculate actual packet size from header
    // dlen is in quadlets (4-byte units), so packet size = header + (dlen * 4)
    const size_t packet_size = cbPKT_HEADER_SIZE + (pkt.cbpkt_header.dlen * 4);
    return sendRaw(&pkt, packet_size);
}

Result<void> DeviceSession::sendTranslated(const cbPKT_GENERIC& pkt) {
    using cbproto::PacketTranslator;
    using cbproto::cbPKT_HEADER_311;
    using cbproto::cbPKT_HEADER_400;
    using cbproto::HEADER_SIZE_311;
    using cbproto::HEADER_SIZE_400;
    using cbproto::HEADER_SIZE_410;

    uint8_t dest[cbPKT_MAX_SIZE];

    switch (m_impl->send_protocol) {
    case ProtocolVersion::PROTOCOL_311: {
        // 3.11 header: 32-bit tick timestamp, 8-bit type, 8-bit dlen.
        if (pkt.cbpkt_header.type > 0xFF) {
            return Result<void>::error("Packet type too large for protocol 3.11 (max 255)");
        }
        if (pkt.cbpkt_header.dlen > 0xFF) {
            return Result<void>::error("Packet dlen too large for protocol 3.11 (max 255)");
        }
        auto& dest_header = *reinterpret_cast<cbPKT_HEADER_311*>(&dest[0]);
        dest_header.time = static_cast<uint32_t>(pkt.cbpkt_header.time * 30000 / 1000000000);
        dest_header.chid = pkt.cbpkt_header.chid;
        dest_header.type = static_cast<uint8_t>(pkt.cbpkt_header.type);  // Narrowing!
        dest_header.dlen = static_cast<uint8_t>(pkt.cbpkt_header.dlen);  // Narrowing!
        const size_t dest_dlen = PacketTranslator::translatePayload_current_to_311(pkt, dest);
        dest_header.dlen = static_cast<uint8_t>(dest_dlen);
        return sendRaw(dest, HEADER_SIZE_311 + dest_header.dlen * 4);
    }
    case ProtocolVersion::PROTOCOL_400: {
        // 4.0 header: 64-bit timestamp, 8-bit type, 16-bit dlen, 16-bit reserved.
        auto& dest_header = *reinterpret_cast<cbPKT_HEADER_400*>(&dest[0]);
        dest_header.time = pkt.cbpkt_header.time;
        dest_header.chid = pkt.cbpkt_header.chid;
        dest_header.type = static_cast<uint8_t>(pkt.cbpkt_header.type);
        dest_header.dlen = pkt.cbpkt_header.dlen;
        dest_header.instrument = pkt.cbpkt_header.instrument;
        dest_header.reserved = static_cast<uint16_t>(pkt.cbpkt_header.reserved);
        const size_t dest_dlen = PacketTranslator::translatePayload_current_to_400(pkt, dest);
        dest_header.dlen = static_cast<uint16_t>(dest_dlen);
        return sendRaw(dest, HEADER_SIZE_400 + dest_header.dlen * 4);
    }
    case ProtocolVersion::PROTOCOL_410: {
        // 4.1 header is identical to current; only the payload may differ.
        cbPKT_GENERIC out;
        std::memcpy(&out, &pkt, sizeof(cbPKT_GENERIC));
        auto* out_bytes = reinterpret_cast<uint8_t*>(&out);
        const size_t dest_dlen = PacketTranslator::translatePayload_current_to_410(pkt, out_bytes);
        out.cbpkt_header.dlen = dest_dlen;
        return sendRaw(out_bytes, HEADER_SIZE_410 + out.cbpkt_header.dlen * 4);
    }
    default:
        break;
    }

    // send_protocol is current/unknown — send unchanged (should not happen: the
    // caller only routes here for legacy protocols).
    const size_t packet_size = cbPKT_HEADER_SIZE + (pkt.cbpkt_header.dlen * 4);
    return sendRaw(&pkt, packet_size);
}

Result<void> DeviceSession::sendPackets(const std::vector<cbPKT_GENERIC>& pkts) {
    if (pkts.empty()) {
        return Result<void>::error("Empty packet vector");
    }

    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }

    // Send each packet as its own datagram (no coalescing).  The receiver's
    // kernel UDP buffer can be as small as 8 KB (~8 CHANINFO packets), so we
    // must not send faster than it can drain -- but the pacing lives in
    // sendPacket(), which every packet below passes through.
    //
    // This loop used to add its own throttle: 8 packets back to back, then
    // Sleep(1), with the system timer resolution raised so that sleep landed
    // at 1 ms rather than ~15 ms.  That is redundant now, and it was the
    // coarser of the two -- it deliberately filled the receiver's buffer
    // before pausing (125 us per packet averaged, in bursts of 8), where
    // sendPacket() spaces every configuration packet by 200 us and never
    // bursts.  Removing it leaves pacing strictly gentler on the receiver.
    for (const auto& pkt : pkts) {
        if (auto result = sendPacket(pkt); result.isError()) {
            return result;
        }
    }

    return Result<void>::ok();
}

Result<void> DeviceSession::sendRaw(const void* buffer, const size_t size) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }

    if (!buffer || size == 0) {
        return Result<void>::error("Invalid buffer or size");
    }

    t_sendto_before = std::chrono::steady_clock::now();
    const int bytes_sent = sendto(
        m_impl->socket,
        (const char*)buffer,
        size,
        0,
        reinterpret_cast<SOCKADDR *>(&m_impl->send_addr),
        sizeof(m_impl->send_addr)
    );
    t_sendto_after = std::chrono::steady_clock::now();

    if (bytes_sent == SOCKET_ERROR_VALUE) {
#ifdef _WIN32
        int err = WSAGetLastError();
        return Result<void>::error("Send failed with error: " + std::to_string(err));
#else
        return Result<void>::error("Send failed with error: " + std::string(strerror(errno)));
#endif
    }

    return Result<void>::ok();
}

bool DeviceSession::isConnected() const {
    return m_impl && m_impl->connected;
}

const ConnectionParams& DeviceSession::getConnectionParams() const {
    return m_impl->config;
}

ProtocolVersion DeviceSession::getProtocolVersion() const {
    return ProtocolVersion::PROTOCOL_CURRENT;
}

const cbproto::DeviceConfig& DeviceSession::getDeviceConfig() const {
    return m_impl->device_config;
}

const cbPKT_SYSINFO& DeviceSession::getSysInfo() const {
    return m_impl->device_config.sysinfo;
}

const cbPKT_CHANINFO* DeviceSession::getChanInfo(const uint32_t chan_id) const {
    if (chan_id < 1 || chan_id > cbMAXCHANS) {
        return nullptr;
    }
    return &m_impl->device_config.chaninfo[chan_id - 1];
}

void DeviceSession::close() {
    if (!m_impl) return;

    if (m_impl->socket != INVALID_SOCKET_VALUE) {
        closeSocket(m_impl->socket);
        m_impl->socket = INVALID_SOCKET_VALUE;
    }

    m_impl->connected = false;
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Utility Functions
///////////////////////////////////////////////////////////////////////////////////////////////////

std::string detectClientAddress(DeviceType type) {
    // nPlayServer sends unicast to 127.0.0.1.  Bind to loopback so the socket
    // only receives loopback traffic, avoiding cross-talk with Gemini devices
    // that share the same port (51002) on the network interface.
    if (type == DeviceType::NPLAY) {
        return "127.0.0.1";
    }

#ifdef __APPLE__
    // On macOS with multiple interfaces, use 0.0.0.0 (bind to all interfaces)
    // macOS routing will handle interface selection via IP_BOUND_IF
    return "0.0.0.0";
#else
#ifdef _WIN32
    // Find a Windows adapter with IPv4 in 192\.168\.137\.* (Cerebus default ICS subnet).
    // If found, return its unicast IPv4 address; otherwise return 0\.0\.0\.0.
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    const ULONG family = AF_UNSPEC;

    ULONG bufLen = 16 * 1024;
    std::vector<uint8_t> buffer(bufLen);
    auto addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());

    DWORD ret = GetAdaptersAddresses(family, flags, nullptr, addrs, &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(bufLen);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        ret = GetAdaptersAddresses(family, flags, nullptr, addrs, &bufLen);
    }
    if (ret != NO_ERROR) {
        return "0.0.0.0";
    }

    for (IP_ADAPTER_ADDRESSES* aa = addrs; aa != nullptr; aa = aa->Next) {
        // Skip adapters that are down or loopback
        if (aa->OperStatus != IfOperStatusUp) continue;
        if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

        for (IP_ADAPTER_UNICAST_ADDRESS* ua = aa->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr) continue;
            if (ua->Address.lpSockaddr->sa_family != AF_INET) continue;

            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            char ip[INET_ADDRSTRLEN] = {};
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;

            // Match 192\.168\.137\.* prefix
            if (std::strncmp(ip, "192.168.137.", 12) == 0) {
                return std::string(ip);
            }
        }
    }

    // Fallback: bind to all interfaces
    return "0.0.0.0";
#else
    // Linux: To receive UDP broadcast packets, we must bind to the broadcast address
    // (not the interface's unicast IP). Linux does not deliver broadcast packets to
    // sockets bound to a specific unicast address.
    struct ifaddrs *ifaddr, *ifa;
    std::string result = "0.0.0.0";  // Default fallback

    if (getifaddrs(&ifaddr) != -1) {
        for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET)
                continue;

            struct sockaddr_in* addr = (struct sockaddr_in*)ifa->ifa_addr;
            char ip_str[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &addr->sin_addr, ip_str, INET_ADDRSTRLEN);

            // Check if this is a 192.168.137.x address
            if (std::strncmp(ip_str, "192.168.137.", 12) == 0) {
                // Found the Cerebus interface - use the broadcast address to receive broadcasts
                result = cbNET_UDP_ADDR_BCAST;  // "192.168.137.255"
                break;
            }
        }
        freeifaddrs(ifaddr);
    }

    return result;
#endif
#endif
}

///--------------------------------------------------------------------------------------------
/// Protocol Commands
///--------------------------------------------------------------------------------------------

Result<void> DeviceSession::setSystemRunLevel(const uint32_t runlevel, const uint32_t resetque, const uint32_t runflags) {
    // Create runlevel command packet
    cbPKT_SYSINFO sysinfo = {};

    // Fill header
    sysinfo.cbpkt_header.time = 1;
    sysinfo.cbpkt_header.chid = cbPKTCHAN_CONFIGURATION;
    sysinfo.cbpkt_header.type = cbPKTTYPE_SYSSETRUNLEV;
    sysinfo.cbpkt_header.dlen = cbPKTDLEN_SYSINFO;
    sysinfo.cbpkt_header.instrument = 0;

    // Fill payload
    sysinfo.runlevel = runlevel;
    sysinfo.resetque = resetque;
    sysinfo.runflags = runflags;

    // Send the packet (caller handles waiting for response)
    // Safe to reinterpret_cast since cbPKT_GENERIC is designed to hold any packet type
    return sendPacket(*reinterpret_cast<cbPKT_GENERIC*>(&sysinfo));
}

Result<void> DeviceSession::setSystemRunLevelSync(uint32_t runlevel, uint32_t resetque,
                                                   uint32_t runflags,
                                                   std::chrono::milliseconds timeout) {
    // Determine expected runlevel in response:
    // - HARDRESET returns STANDBY (after 2 packets)
    // - RESET returns RUNNING (after 2 packets)
    // - Others return the same runlevel
    uint32_t expected_runlevel;
    switch (runlevel) {
        case cbRUNLEVEL_HARDRESET:
            expected_runlevel = cbRUNLEVEL_STANDBY;
            break;
        case cbRUNLEVEL_RESET:
            expected_runlevel = cbRUNLEVEL_RUNNING;
            break;
        default:
            expected_runlevel = runlevel;
            break;
    }

    return sendAndWait(
        [this, runlevel, resetque, runflags]() {
            return setSystemRunLevel(runlevel, resetque, runflags);
        },
        [expected_runlevel](const cbPKT_HEADER* hdr) {
            if ((hdr->chid & cbPKTCHAN_CONFIGURATION) != cbPKTCHAN_CONFIGURATION ||
                hdr->type != cbPKTTYPE_SYSREPRUNLEV) {
                return false;
            }
            // Cast to full packet to check runlevel field
            auto* sysinfo = reinterpret_cast<const cbPKT_SYSINFO*>(hdr);
            return sysinfo->runlevel == expected_runlevel;
        },
        timeout
    );
}

Result<void> DeviceSession::requestConfiguration() {
    if (!m_impl) {
        return Result<void>::error("Device not initialized");
    }

    // Create REQCONFIGALL packet
    cbPKT_GENERIC pkt = {};
    pkt.cbpkt_header.time = 1;
    pkt.cbpkt_header.chid = cbPKTCHAN_CONFIGURATION;
    pkt.cbpkt_header.type = cbPKTTYPE_REQCONFIGALL;
    pkt.cbpkt_header.dlen = 0;  // No payload
    pkt.cbpkt_header.instrument = 0;

    // Send the packet
    return sendPacket(pkt);
}

Result<void> DeviceSession::requestConfigurationSync(std::chrono::milliseconds timeout) {
    return sendAndWait(
        [this]() { return requestConfiguration(); },
        [](const cbPKT_HEADER* hdr) {
            return (hdr->chid & cbPKTCHAN_CONFIGURATION) == cbPKTCHAN_CONFIGURATION &&
                   hdr->type == cbPKTTYPE_SYSREP;
        },
        timeout
    );
}

Result<void> DeviceSession::performHandshakeSync(std::chrono::milliseconds timeout) {
    if (!m_impl) {
        return Result<void>::error("Device not initialized");
    }

    // Step 1: Try to set runlevel to RUNNING
    auto result = setSystemRunLevelSync(cbRUNLEVEL_RUNNING, 0, 0, std::chrono::milliseconds(10));
    if (result.isError()) {
        // If this fails, it's not critical - device may already be in a different state
        // Continue with the handshake process
    }

    // Step 2: Check current runlevel
    uint32_t current_runlevel = m_impl->device_config.sysinfo.runlevel;

    // Step 3: If not RUNNING, do HARDRESET
    if (current_runlevel != cbRUNLEVEL_RUNNING) {
        result = setSystemRunLevelSync(cbRUNLEVEL_HARDRESET, 0, 0, timeout);
        if (result.isError()) {
            return result;  // HARDRESET failed
        }
        // After HARDRESET, we should be in STANDBY
    }

    // Step 4: Request configuration.
    result = requestConfigurationSync(timeout);
    if (result.isError()) {
        return result;
    }

    // Step 5: Do (soft) RESET if not RUNNING
    current_runlevel = m_impl->device_config.sysinfo.runlevel;
    if (current_runlevel != cbRUNLEVEL_RUNNING) {
        result = setSystemRunLevelSync(cbRUNLEVEL_RESET, 0, 0, timeout);
        if (result.isError()) {
            return result;
        }
        // After RESET, we should be in RUNNING
    }

    // Verify we're in RUNNING state
    current_runlevel = m_impl->device_config.sysinfo.runlevel;
    if (current_runlevel != cbRUNLEVEL_RUNNING) {
        return Result<void>::error("Failed to reach RUNNING state after handshake");
    }

    return Result<void>::ok();
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Clock Synchronization
///////////////////////////////////////////////////////////////////////////////////////////////////

Result<void> DeviceSession::sendClockProbe() {
    if (!m_impl || !m_impl->connected)
        return Result<void>::error("Device not connected");

    // Probe round trips are unreliable before the device reaches RUNNING.
    if (m_impl->device_config.sysinfo.runlevel != cbRUNLEVEL_RUNNING)
        return Result<void>::error("Clock probe skipped: device not RUNNING");

    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(m_impl->clock_probe_mutex);
        // Checked under the lock so a burst starting concurrently either is
        // seen here or cancels this probe in beginConfigBurst().
        if (now - m_impl->config_burst_since < Impl::kConfigBurstMaxAge)
            return Result<void>::error("Clock probe skipped: configuration burst in progress");
        static const std::string forced = [] {
            const char* v = std::getenv("CBSDK_CLOCK_PROBE");
            return std::string(v ? v : "");
        }();
        auto& kind = m_impl->probe_kind;
        auto& pending = m_impl->pending_clock_probe;
        if (kind == Impl::ProbeKind::Unknown) {
            const bool legacy = m_impl->send_protocol != ProtocolVersion::PROTOCOL_CURRENT &&
                                m_impl->send_protocol != ProtocolVersion::UNKNOWN;
            if (forced == "nplay" || (legacy && forced != "timesync"))
                kind = Impl::ProbeKind::NPlay;
            else if (pending.active && pending.timesync &&
                     ++m_impl->timesync_unanswered >= Impl::kTimeSyncMaxUnanswered &&
                     forced != "timesync")
                kind = Impl::ProbeKind::NPlay;   // the device ignores TIMESYNC requests
        }
        pending.t1_local = now;
        pending.active = true;
        pending.timesync = kind != Impl::ProbeKind::NPlay;
        // Both probe kinds carry this back: TIMESYNC as t1_client_tx, nPlay as the echoed .stime.
        pending.t1_echo = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
        if (pending.timesync)
            pending.id = m_impl->timesync_next_id++;
    }

    auto stampT1 = [this, now] {
        // t1 is the middle of the sendto() call, not the time before sendPacket(): that may wait
        // up to 200 us for configuration pacing, and the datagram leaves during sendto(), which
        // takes 20-50 us on macOS (longer when idle: Apple Silicon power states).  Measured
        // against a gPTP reference on a Mac mini, the midpoint's error stayed within a 3 us range
        // across CPU load, probe rate and traffic; t1 before sendto moved 6 us, after it 9 us.
        // If the reply has already been taken (it can't come back within microseconds), keep it.
        const auto t1 = t_sendto_before + (t_sendto_after - t_sendto_before) / 2;
        std::lock_guard<std::mutex> lock(m_impl->clock_probe_mutex);
        if (m_impl->pending_clock_probe.active && m_impl->pending_clock_probe.t1_local == now)
            m_impl->pending_clock_probe.t1_local = t1;
    };

    if (m_impl->pending_clock_probe.timesync) {
        cbPKT_TIMESYNC ts{};
        ts.cbpkt_header.chid = cbPKTCHAN_CONFIGURATION;
        ts.cbpkt_header.type = cbPKTTYPE_TIMESYNCSET;
        ts.cbpkt_header.dlen = cbPKTDLEN_TIMESYNC;
        {
            std::lock_guard<std::mutex> lock(m_impl->clock_probe_mutex);
            ts.id = m_impl->pending_clock_probe.id;
            ts.t1_client_tx = m_impl->pending_clock_probe.t1_echo;
#ifdef __linux__
            m_impl->pending_clock_probe.has_tx_ts_id = false;
#endif
        }
#ifdef __linux__
        if (m_impl->use_so_timestamping &&
            (m_impl->send_protocol == ProtocolVersion::PROTOCOL_CURRENT ||
             m_impl->send_protocol == ProtocolVersion::UNKNOWN)) {
            iovec iov{&ts, cbPKT_HEADER_SIZE + (ts.cbpkt_header.dlen * 4)};
            alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(uint32_t))] = {};
            msghdr msg{};
            msg.msg_name = &m_impl->send_addr;
            msg.msg_namelen = sizeof(m_impl->send_addr);
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = ctrl;
            msg.msg_controllen = sizeof(ctrl);
            cmsghdr* cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SO_TIMESTAMPING;
            cm->cmsg_len = CMSG_LEN(sizeof(uint32_t));
            const uint32_t tx_flags = SOF_TIMESTAMPING_TX_SOFTWARE;
            std::memcpy(CMSG_DATA(cm), &tx_flags, sizeof(tx_flags));
            t_sendto_before = std::chrono::steady_clock::now();
            const ssize_t sent = sendmsg(m_impl->socket, &msg, 0);
            t_sendto_after = std::chrono::steady_clock::now();
            if (sent == SOCKET_ERROR_VALUE) {
                return Result<void>::error("Send failed with error: " + std::string(strerror(errno)));
            }
            {
                std::lock_guard<std::mutex> lock(m_impl->clock_probe_mutex);
                if (m_impl->pending_clock_probe.active && m_impl->pending_clock_probe.t1_local == now) {
                    m_impl->pending_clock_probe.t1_local =
                        t_sendto_before + (t_sendto_after - t_sendto_before) / 2;
                    m_impl->pending_clock_probe.tx_ts_id = m_impl->tx_ts_next_id++;
                    m_impl->pending_clock_probe.has_tx_ts_id = true;
                }
            }
            return Result<void>::ok();
        }
#endif
        cbPKT_GENERIC generic{};
        std::memcpy(&generic, &ts, sizeof(ts));
        auto result = sendPacket(generic);
        if (result.isOk()) stampT1();
        return result;
    }

    // Send nPlay packet as clock probe. The host send time goes in .stime;
    // firmware writes a fresh clock_gettime(ptp_clkid) into .etime before echoing back.
    // Use an undefined mode (0xFFFF) so the device/nPlay server won't act on it
    // but will still echo the packet back for our ping-pong clock loop.
    cbPKT_NPLAY pkt{};
    pkt.cbpkt_header.chid = cbPKTCHAN_CONFIGURATION;
    pkt.cbpkt_header.type = cbPKTTYPE_NPLAYSET;
    pkt.cbpkt_header.dlen = cbPKTDLEN_NPLAY;
    pkt.mode = 0xFFFF;
    pkt.stime = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            now.time_since_epoch()).count());

    auto result = sendPacket(*reinterpret_cast<const cbPKT_GENERIC*>(&pkt));
    if (result.isOk()) stampT1();
    return result;
}

std::optional<std::chrono::steady_clock::time_point>
DeviceSession::toLocalTime(uint64_t device_time_ns) const {
    if (!m_impl) return std::nullopt;
    return m_impl->clock_sync.toLocalTime(device_time_ns);
}

std::optional<uint64_t>
DeviceSession::toDeviceTime(std::chrono::steady_clock::time_point local_time) const {
    if (!m_impl) return std::nullopt;
    return m_impl->clock_sync.toDeviceTime(local_time);
}

std::optional<int64_t> DeviceSession::getOffsetNs() const {
    if (!m_impl) return std::nullopt;
    return m_impl->clock_sync.getOffsetNs();
}

std::optional<int64_t> DeviceSession::getInternalOffsetNs() const {
    if (!m_impl) return std::nullopt;
    return m_impl->clock_sync.getInternalOffsetNs();
}

std::optional<int64_t> DeviceSession::getUncertaintyNs() const {
    if (!m_impl) return std::nullopt;
    return m_impl->clock_sync.getUncertaintyNs();
}

uint64_t DeviceSession::syncEpoch() const {
    if (!m_impl) return 0;
    return m_impl->clock_sync.syncEpoch();
}

void DeviceSession::setExternalClockOffset(std::optional<int64_t> offset_ns,
                                            std::optional<int64_t> uncertainty_ns) {
    if (!m_impl) return;
    m_impl->clock_sync.setExternalOffset(offset_ns, uncertainty_ns);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Channel Configuration
///////////////////////////////////////////////////////////////////////////////////////////////////

bool DeviceSession::channelMatchesType(const cbPKT_CHANINFO& chaninfo, const ChannelType chanType) {
    const uint32_t caps = chaninfo.chancaps;
    const uint32_t ainpcaps = chaninfo.ainpcaps;
    const uint32_t aoutcaps = chaninfo.aoutcaps;
    const uint32_t dinpcaps = chaninfo.dinpcaps;

    // Channel must exist and be connected
    if ((cbCHAN_EXISTS | cbCHAN_CONNECTED) != (caps & (cbCHAN_EXISTS | cbCHAN_CONNECTED))) {
        return false;
    }

    // Check type-specific capabilities
    switch (chanType) {
        case ChannelType::FRONTEND:
            // Front-end: analog input + isolated
            return (cbCHAN_AINP | cbCHAN_ISOLATED) == (caps & (cbCHAN_AINP | cbCHAN_ISOLATED));

        case ChannelType::ANALOG_IN:
            // Analog input but not isolated
            return (cbCHAN_AINP) == (caps & (cbCHAN_AINP | cbCHAN_ISOLATED));

        case ChannelType::ANALOG_OUT:
            // Analog output but not audio
            return (cbCHAN_AOUT == (caps & cbCHAN_AOUT)) &&
                   (cbAOUT_AUDIO != (aoutcaps & cbAOUT_AUDIO));

        case ChannelType::AUDIO:
            // Analog output + audio flag
            return (cbCHAN_AOUT == (caps & cbCHAN_AOUT)) &&
                   (cbAOUT_AUDIO == (aoutcaps & cbAOUT_AUDIO));

        case ChannelType::DIGITAL_IN:
            // Digital input with mask (but not serial)
            return (cbCHAN_DINP == (caps & cbCHAN_DINP)) &&
                   (dinpcaps & cbDINP_MASK) &&
                   !(dinpcaps & cbDINP_SERIALMASK);

        case ChannelType::SERIAL:
            // Digital input with serial mask
            return (cbCHAN_DINP == (caps & cbCHAN_DINP)) &&
                   (dinpcaps & cbDINP_SERIALMASK);

        case ChannelType::DIGITAL_OUT:
            // Digital output
            return cbCHAN_DOUT == (caps & cbCHAN_DOUT);

        default:
            return false;
    }
}

size_t DeviceSession::countChannelsOfType(const ChannelType chanType, const size_t maxCount) const {
    if (!m_impl) return 0;

    size_t count = 0;
    for (uint32_t chan = 1; chan <= cbMAXCHANS && count < maxCount; ++chan) {
        const auto& chaninfo = m_impl->device_config.chaninfo[chan - 1];
        if (channelMatchesType(chaninfo, chanType)) {
            count++;
        }
    }
    return count;
}

Result<void> DeviceSession::setChannelsGroupByType(const size_t nChans, const ChannelType chanType, const DeviceRate group_id, const bool disableOthers) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }

    // Build vector of packets for all matching channels
    std::vector<cbPKT_GENERIC> packets;
    packets.reserve(nChans);

    size_t count = 0;
    for (uint32_t chan = 1; chan <= cbMAXCHANS; ++chan) {
        if (!disableOthers && count >= nChans) {
            break;  // Only configure beyond nChans if disabling others
        }

        auto& chaninfo = m_impl->device_config.chaninfo[chan - 1];

        // Check if this channel matches the requested type
        if (!channelMatchesType(chaninfo, chanType)) {
            continue;
        }

        // Create channel config packet
        cbPKT_CHANINFO pkt = chaninfo;  // Copy current config
        pkt.chan = chan;

        const auto grp = count < nChans ? group_id : DeviceRate::NONE;  // Set to group_id or disable (0)

        // Apply group-specific logic
        if (grp != DeviceRate::NONE && grp != DeviceRate::SR_RAW) {
            pkt.cbpkt_header.type = cbPKTTYPE_CHANSETSMP; // only need SMP for this.
            pkt.smpgroup = static_cast<uint32_t>(grp);

            // Set filter based on group mapping: {1: 5, 2: 6, 3: 7, 4: 10}
            constexpr uint32_t filter_map[] = {0, 5, 6, 7, 10, 0, 0};
            pkt.smpfilter = filter_map[static_cast<uint32_t>(grp)];

            if (grp == DeviceRate::SR_30000) {
                // Further disable raw stream (group 6) when enabling group 5; requires cbPKTTYPE_CHANSET
                pkt.cbpkt_header.type = cbPKTTYPE_CHANSET;
                pkt.ainpopts &= ~cbAINP_RAWSTREAM;  // Clear group 6 flag
            }
        }
        else if (grp == DeviceRate::SR_RAW) {
            // Group 6: Raw
            pkt.cbpkt_header.type = cbPKTTYPE_CHANSETAINP;
            pkt.ainpopts |= cbAINP_RAWSTREAM;  // Set group 6 flag
        }
        else if (grp == DeviceRate::NONE) {
            // Group 0: disable all groups including raw (group 6)
            pkt.cbpkt_header.type = cbPKTTYPE_CHANSET;
            pkt.smpgroup = 0;
            pkt.ainpopts &= ~cbAINP_RAWSTREAM;  // Clear group 6 flag
        }

        // Add packet to vector
        packets.push_back(*reinterpret_cast<cbPKT_GENERIC*>(&pkt));
        count++;
    }

    if (packets.empty()) {
        return Result<void>::error("No channels found matching type");
    }

    // Send all packets coalesced into minimal datagrams
    return sendPackets(packets);
}

Result<void> DeviceSession::setChannelsGroupSync(const size_t nChans, const ChannelType chanType, const DeviceRate group_id, const std::chrono::milliseconds timeout) {
    // Count matching channels, capped by requested count
    const size_t total_matching = std::min(nChans, countChannelsOfType(chanType, cbMAXCHANS));
    if (total_matching == 0) {
        return Result<void>::error("No channels found matching type");
    }

    return sendAndWait(
        [this, nChans, chanType, group_id]() {
            return setChannelsGroupByType(nChans, chanType, group_id, true);
        },
        [](const cbPKT_HEADER* hdr) {
            return (hdr->chid & cbPKTCHAN_CONFIGURATION) == cbPKTCHAN_CONFIGURATION &&
                   (hdr->type == cbPKTTYPE_CHANREPAINP || hdr->type == cbPKTTYPE_CHANREPSMP || hdr->type == cbPKTTYPE_CHANREP);
        },
        timeout,
        total_matching
    );
}

Result<void> DeviceSession::setChannelsACInputCouplingByType(const size_t nChans, const ChannelType chanType, const bool enabled) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }

    // Build vector of packets for all matching channels
    std::vector<cbPKT_GENERIC> packets;
    packets.reserve(nChans);

    size_t count = 0;
    for (uint32_t chan = 1; chan <= cbMAXCHANS && count < nChans; ++chan) {
        const auto& chaninfo = m_impl->device_config.chaninfo[chan - 1];

        // Check if this channel matches the requested type
        if (!channelMatchesType(chaninfo, chanType)) {
            continue;
        }

        // Create channel config packet
        cbPKT_CHANINFO pkt = chaninfo;  // Start with current config
        pkt.cbpkt_header.type = cbPKTTYPE_CHANSETAINP;  // Use analog input set command
        pkt.chan = chan;

        // Set or clear offset correction flag
        if (enabled) {
            pkt.ainpopts |= cbAINP_OFFSET_CORRECT;
        } else {
            pkt.ainpopts &= ~cbAINP_OFFSET_CORRECT;
        }

        // Add packet to vector
        packets.push_back(*reinterpret_cast<cbPKT_GENERIC*>(&pkt));
        count++;
    }

    if (packets.empty()) {
        return Result<void>::error("No channels found matching type");
    }

    // Send all packets coalesced into minimal datagrams
    return sendPackets(packets);
}

Result<void> DeviceSession::setChannelsACInputCouplingSync(const size_t nChans, const ChannelType chanType, const bool enabled, const std::chrono::milliseconds timeout) {
    const size_t total_matching = std::min(nChans, countChannelsOfType(chanType, cbMAXCHANS));
    return sendAndWait(
        [this, nChans, chanType, enabled]() {
            return setChannelsACInputCouplingByType(nChans, chanType, enabled);
        },
        [](const cbPKT_HEADER* hdr) {
            return (hdr->chid & cbPKTCHAN_CONFIGURATION) == cbPKTCHAN_CONFIGURATION &&
                   hdr->type == cbPKTTYPE_CHANREPAINP;
        },
        timeout,
        total_matching
    );
}

Result<void> DeviceSession::setChannelsSpikeSortingByType(const size_t nChans, const ChannelType chanType, const uint32_t sortOptions) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }

    // Build vector of packets for all matching channels
    std::vector<cbPKT_GENERIC> packets;
    packets.reserve(nChans);

    // Configure first nChans channels of type chanType
    for (size_t i = 0; i < nChans && i < cbMAXCHANS; ++i) {
        const uint32_t chan = i + 1;
        const auto& chaninfo = m_impl->device_config.chaninfo[i];

        // Check if this channel matches the requested type
        if (!channelMatchesType(chaninfo, chanType)) {
            continue;
        }

        // Create channel config packet.
        //
        // Use CHANSET so the firmware applies the spkopts modification.
        // CHANSETSPKTHR (used by older revisions) only reads spkthrlevel
        // server-side, so the spkopts changes were silently dropped.
        cbPKT_CHANINFO pkt = chaninfo;  // Start with current config
        pkt.cbpkt_header.type = cbPKTTYPE_CHANSET;
        pkt.chan = chan;

        // Clear all spike sorting flags and set new ones
        pkt.spkopts &= ~cbAINPSPK_ALLSORT;
        pkt.spkopts |= sortOptions;

        // Add packet to vector
        packets.push_back(*reinterpret_cast<cbPKT_GENERIC*>(&pkt));
    }

    if (packets.empty()) {
        return Result<void>::ok();  // No matching channels, but not an error
    }

    // Send all packets coalesced into minimal datagrams
    return sendPackets(packets);
}

Result<void> DeviceSession::setChannelsSpikeSortingSync(const size_t nChans, const ChannelType chanType, const uint32_t sortOptions, const std::chrono::milliseconds timeout) {
    const size_t total_matching = std::min(nChans, countChannelsOfType(chanType, cbMAXCHANS));

    return sendAndWait(
        [this, nChans, chanType, sortOptions]() {
            return setChannelsSpikeSortingByType(nChans, chanType, sortOptions);
        },
        [](const cbPKT_HEADER* hdr) {
            // CHANSET broadcasts a CHANREP echo (not CHANREPSPKTHR).
            return (hdr->chid & cbPKTCHAN_CONFIGURATION) == cbPKTCHAN_CONFIGURATION &&
                   hdr->type == cbPKTTYPE_CHANREP;
        },
        timeout,
        total_matching
    );
}

Result<void> DeviceSession::setSpikeExtraction(const size_t nChans, const ChannelType chanType, const bool enabled) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }

    std::vector<cbPKT_GENERIC> packets;
    packets.reserve(nChans);

    for (size_t i = 0; i < nChans && i < cbMAXCHANS; ++i) {
        const uint32_t chan = i + 1;
        const auto& chaninfo = m_impl->device_config.chaninfo[i];

        if (!channelMatchesType(chaninfo, chanType))
            continue;

        cbPKT_CHANINFO pkt = chaninfo;
        pkt.cbpkt_header.type = cbPKTTYPE_CHANSETSPK;  // Spike set (not threshold)
        pkt.chan = chan;

        // Toggle the EXTRACT bit
        pkt.spkopts &= ~cbAINPSPK_EXTRACT;
        if (enabled)
            pkt.spkopts |= cbAINPSPK_EXTRACT;

        packets.push_back(*reinterpret_cast<cbPKT_GENERIC*>(&pkt));
    }

    if (packets.empty())
        return Result<void>::ok();

    return sendPackets(packets);
}

Result<void> DeviceSession::setChannelConfig(const cbPKT_CHANINFO& chaninfo) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }
    const auto& pkt = reinterpret_cast<const cbPKT_GENERIC&>(chaninfo);
    return sendPacket(pkt);
}

Result<void> DeviceSession::setDigitalOutput(const uint32_t chan_id, const uint16_t value) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }
    cbPKT_SET_DOUT pkt = {};
    pkt.cbpkt_header.chid = cbPKTCHAN_CONFIGURATION;
    pkt.cbpkt_header.type = cbPKTTYPE_SET_DOUTSET;
    pkt.cbpkt_header.dlen = cbPKTDLEN_SET_DOUT;
    pkt.chan = static_cast<uint16_t>(chan_id);
    pkt.value = value;
    return sendPacket(reinterpret_cast<const cbPKT_GENERIC&>(pkt));
}

Result<void> DeviceSession::sendComment(const std::string& comment, const uint32_t rgba, const uint8_t charset) {
    if (!m_impl || !m_impl->connected) {
        return Result<void>::error("Device not connected");
    }
    cbPKT_COMMENT pkt = {};
    pkt.cbpkt_header.chid = cbPKTCHAN_CONFIGURATION;
    pkt.cbpkt_header.type = cbPKTTYPE_COMMENTSET;
    pkt.cbpkt_header.dlen = cbPKTDLEN_COMMENT;
    pkt.info.charset = charset;
    pkt.timeStarted = 0;
    pkt.rgba = rgba;

    const size_t len = std::min(comment.size(), static_cast<size_t>(cbMAX_COMMENT - 1));
    std::memcpy(pkt.comment, comment.c_str(), len);
    pkt.comment[len] = '\0';

    return sendPacket(reinterpret_cast<const cbPKT_GENERIC&>(pkt));
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Configuration Management
///////////////////////////////////////////////////////////////////////////////////////////////////

void DeviceSession::updateConfigFromBuffer(const void* buffer, const size_t bytes) {
    if (!buffer || bytes == 0 || !m_impl) {
        return;  // Nothing to process
    }

    // If probe-based clock sync is unreliable (e.g., NSP header->time
    // running at the wrong rate), fall back to data-packet timestamps.
    // Track the LAST data packet's timestamp in the datagram — it is
    // closest to the actual send time (earlier packets may be ~1 ms
    // stale from the start of the device's transmit batch).
    const bool need_fallback_clock_sample = !m_impl->clock_sync.probesAreReliable();
    uint64_t last_data_time = 0;

    // Parse packets in buffer and update device_config for configuration packets
    const auto* buff_bytes = static_cast<const uint8_t*>(buffer);
    size_t offset = 0;

    while (offset + cbPKT_HEADER_SIZE <= bytes) {
        // Read packet header
        const auto* header = reinterpret_cast<const cbPKT_HEADER*>(buff_bytes + offset);
        const size_t packet_size = cbPKT_HEADER_SIZE + (header->dlen * 4);

        // Verify complete packet
        if (offset + packet_size > bytes) {
            break;  // Incomplete packet
        }

        // Count every packet for protocol monitor drop detection
        m_impl->pkts_since_monitor++;

        // Track the last data packet timestamp for fallback clock sync.
        // Data timestamps come from the ADC/PTP clock and are reliable
        // even when probe header->time is broken.
        if (need_fallback_clock_sample &&
            !(header->chid & cbPKTCHAN_CONFIGURATION) &&
            header->time != 0) {
            last_data_time = header->time;
        }

        if ((header->chid & cbPKTCHAN_CONFIGURATION) == cbPKTCHAN_CONFIGURATION) {
            // Configuration packet - process based on type
            if (header->type == cbPKTTYPE_SYSHEARTBEAT) {
                // TODO: Handle heartbeat if needed
                // Central uses this to prevent the system from going idle.
            }
            else if (header->type == cbPKTTYPE_LOGREP) {
                const auto* logrep = reinterpret_cast<const cbPKT_LOG*>(buff_bytes + offset);
                // TODO: if (logrep->mode == cbLOG_MODE_CRITICAL) {}
                // NODO: cbsdk uses this to process comments OnPktLog
            }
            else if ((header->type & 0xF0) == cbPKTTYPE_CHANREP) {
                // NODO: Optionally rename the channel label if this device has a prefix
                //  NSP{instrument}-{label} or Hub{instrument)-{label}
                // Note: Even though CHANSET* packets sent to the device only have some fields that are valid,
                //  and the device indeed only reads those fields, the CHANREP packets sent back by the device
                //  contain the full channel info structure with all fields valid.
                const auto* chaninfo = reinterpret_cast<const cbPKT_CHANINFO*>(buff_bytes + offset);
                if (const uint32_t chan = chaninfo->chan; chan > 0 && chan <= cbMAXCHANS) {
                    // The device always returns the complete channel info, even if only a subset changed.
                    m_impl->device_config.chaninfo[chan-1] = *chaninfo;
                    // Note: If this is exactly type == cbPKTTYPE_CHANREP, then we could invalidate cached spikes.
                    // spk_buffer->cache[chan-1].valid = 0;
                }
            }
            else if (header->type == cbPKTTYPE_REPCONFIGALL) {
                // Config flood starting. Also catches floods another host requested.
                m_impl->beginConfigBurst();
            }
            else if ((header->type & 0xF0) == cbPKTTYPE_SYSREP) {
                const auto* sysinfo = reinterpret_cast<const cbPKT_SYSINFO*>(buff_bytes + offset);
                m_impl->device_config.sysinfo = *sysinfo;

                // Plain SYSREP terminates the config flood (as in requestConfigurationSync).
                if (header->type == cbPKTTYPE_SYSREP) {
                    std::lock_guard<std::mutex> lock(m_impl->clock_probe_mutex);
                    m_impl->config_burst_since = {};
                }

                // If SYSREP arrives after PROCREP established non-Gemini identity,
                // update conversion factors now that sysfreq is available.
                if (!m_impl->timestamps_are_nanoseconds && sysinfo->sysfreq > 0) {
                    uint64_t g = std::gcd(uint64_t(1000000000), uint64_t(sysinfo->sysfreq));
                    m_impl->ts_convert_num = 1000000000 / g;
                    m_impl->ts_convert_den = sysinfo->sysfreq / g;
                }

                // Note: Clock sync probes now use nPlay packets (NPLAYREP), not SYSREPRUNLEV.
                // SYSREPRUNLEV is still processed here for config tracking (sysinfo update above).
            }
            else if (header->type == cbPKTTYPE_GROUPREP) {
                auto const *groupinfo = reinterpret_cast<const cbPKT_GROUPINFO*>(buff_bytes + offset);
                m_impl->device_config.groupinfo[groupinfo->group-1] = *groupinfo;
            }
            // else if (header->type == cbPKTTYPE_COMMENTREP) {
            //     // cbsdk uses this to update comment shared memory: OnPktComment
            // }
            else if (header->type == cbPKTTYPE_FILTREP) {
                auto const *filtinfo = reinterpret_cast<const cbPKT_FILTINFO*>(buff_bytes + offset);
                m_impl->device_config.filtinfo[filtinfo->filt-1] = *filtinfo;
            }
            else if (header->type == cbPKTTYPE_PROCREP) {
                m_impl->device_config.procinfo = *reinterpret_cast<const cbPKT_PROCINFO*>(buff_bytes + offset);

                // Determine timestamp units from processor identity.
                // Gemini devices report ident containing "gemini" and send nanosecond timestamps.
                // Non-Gemini devices (e.g. NPlay: "256-Channel player...") send sample counts.
                const bool is_gemini = cbproto::procInfoIsGemini(m_impl->device_config.procinfo);

                m_impl->timestamps_are_nanoseconds = is_gemini;

                if (!is_gemini) {
                    m_impl->clock_sync.reset();
                    uint32_t sysfreq = m_impl->device_config.sysinfo.sysfreq;
                    if (sysfreq > 0) {
                        uint64_t g = std::gcd(uint64_t(1000000000), uint64_t(sysfreq));
                        m_impl->ts_convert_num = 1000000000 / g;
                        m_impl->ts_convert_den = sysfreq / g;
                    }
                }
            }
            else if (header->type == cbPKTTYPE_BANKREP) {
                auto const *bankinfo = reinterpret_cast<const cbPKT_BANKINFO*>(buff_bytes + offset);
                if (bankinfo->bank < cbMAXBANKS) {
                    m_impl->device_config.bankinfo[bankinfo->bank] = *bankinfo;
                }
            }
            else if (header->type == cbPKTTYPE_SYSPROTOCOLMONITOR) {
                // Not used for clock sync — sent from firmware's 3rd thread after 2 queues,
                // giving it an undefined timestamp delay.
                const auto* mon = reinterpret_cast<const cbPKT_SYSPROTOCOLMONITOR*>(buff_bytes + offset);
                if (m_impl->first_monitor_seen && mon->sentpkts > 0) {
                    m_impl->sent_total += mon->sentpkts;
                    m_impl->recv_total += m_impl->pkts_since_monitor;

                    // Only a cumulative shortfall is real loss; a deficit that
                    // the next interval makes up was just a boundary straddle.
                    const int64_t balance = static_cast<int64_t>(m_impl->sent_total) -
                                            static_cast<int64_t>(m_impl->recv_total);
                    const uint64_t lost = balance > 0 ? static_cast<uint64_t>(balance) : 0;
                    if (lost > m_impl->reported_lost) {
                        auto now = std::chrono::steady_clock::now();
                        if (now - m_impl->last_drop_log_time >= std::chrono::seconds(1)) {
                            fprintf(stderr, "[cbdev] dropped %llu of %llu packets (%.4f%%)\n",
                                    static_cast<unsigned long long>(lost),
                                    static_cast<unsigned long long>(m_impl->sent_total),
                                    100.0 * static_cast<double>(lost) /
                                        static_cast<double>(m_impl->sent_total));
                            m_impl->reported_lost = lost;
                            m_impl->last_drop_log_time = now;
                        }
                    }
                }
                m_impl->first_monitor_seen = true;
                m_impl->pkts_since_monitor = 0;
            }
            else if (header->type == cbPKTTYPE_ADAPTFILTREP) {
                m_impl->device_config.adaptinfo = *reinterpret_cast<const cbPKT_ADAPTFILTINFO*>(buff_bytes + offset);
            }
            else if (header->type == cbPKTTYPE_REFELECFILTREP) {
                m_impl->device_config.refelecinfo = *reinterpret_cast<const cbPKT_REFELECFILTINFO*>(buff_bytes + offset);
            }
            else if (header->type == cbPKTTYPE_SS_MODELREP) {
                auto const *ssmodelrep = reinterpret_cast<const cbPKT_SS_MODELSET*>(buff_bytes + offset);
                uint32_t unit = ssmodelrep->unit_number;
                if (unit == 255) {
                    // Noise. Put it into the last slot.
                    unit = cbMAXUNITS + 1;  // +1 because we init the array with +2.
                }
                // Note: ssmodelrep->chan is 0-based, unlike most other channel fields.
                // Note: ssmodelrep->unit_number is 0-based because unit==0 means unsorted
                m_impl->device_config.spike_sorting.models[ssmodelrep->chan][unit] = *ssmodelrep;
            }
            else if (header->type == cbPKTTYPE_SS_STATUSREP) {
                m_impl->device_config.spike_sorting.status = *reinterpret_cast<const cbPKT_SS_STATUS*>(buff_bytes + offset);
            }
            else if (header->type == cbPKTTYPE_SS_DETECTREP) {
                m_impl->device_config.spike_sorting.detect = *reinterpret_cast<const cbPKT_SS_DETECT*>(buff_bytes + offset);
            }
            else if (header->type == cbPKTTYPE_SS_ARTIF_REJECTREP) {
                m_impl->device_config.spike_sorting.artifact_reject = *reinterpret_cast<const cbPKT_SS_ARTIF_REJECT*>(buff_bytes + offset);
            }
            else if (header->type == cbPKTTYPE_SS_NOISE_BOUNDARYREP) {
                auto const* noise_boundary = reinterpret_cast<const cbPKT_SS_NOISE_BOUNDARY*>(buff_bytes + offset);
                m_impl->device_config.spike_sorting.noise_boundary[noise_boundary->chan-1] = *noise_boundary;
            }
            else if (header->type == cbPKTTYPE_SS_STATISTICSREP) {
                m_impl->device_config.spike_sorting.statistics = *reinterpret_cast<const cbPKT_SS_STATISTICS*>(buff_bytes + offset);
            }
            else if (header->type == cbPKTTYPE_FS_BASISREP) {
                auto const* fs_basis = reinterpret_cast<const cbPKT_FS_BASIS*>(buff_bytes + offset);
                if (fs_basis->chan != 0) {  // chan==0 is for a request packet only
                    m_impl->device_config.spike_sorting.basis[fs_basis->chan-1] = *fs_basis;
                }
            }
            else if (header->type == cbPKTTYPE_LNCREP) {
                m_impl->device_config.lnc = *reinterpret_cast<const cbPKT_LNC*>(buff_bytes + offset);
            }
            else if (header->type == cbPKTTYPE_REPFILECFG) {
                auto const* filecfg = reinterpret_cast<const cbPKT_FILECFG*>(buff_bytes + offset);
                if (filecfg->options == cbFILECFG_OPT_REC
                    || filecfg->options == cbFILECFG_OPT_STOP
                    || filecfg->options == cbFILECFG_OPT_TIMEOUT) {
                    m_impl->device_config.fileinfo = *filecfg;
                }
            }
            // else if (header->type == cbPKTTYPE_REPINITIMPEDANCE) {
            //
            // }
            // else if (header->type == cbPKTTYPE_REPPOLL) {
            //
            // }
            // else if (header->type == cbPKTTYPE_SETUNITSELECTION) {
            //
            // }
            else if (header->type == cbPKTTYPE_REPNTRODEINFO) {
                auto const* ntrodeinfo = reinterpret_cast<const cbPKT_NTRODEINFO*>(buff_bytes + offset);
                m_impl->device_config.ntrodeinfo[ntrodeinfo->ntrode-1] = *ntrodeinfo;
            }
            // else if (header->type == cbPKTTYPE_NMREP) {
            //     // NODO: Abandon NM support
            // }
            else if (header->type == cbPKTTYPE_WAVEFORMREP) {
                const auto* waveformrep = reinterpret_cast<const cbPKT_AOUT_WAVEFORM*>(buff_bytes + offset);
                uint16_t chan = waveformrep->chan;
                // Analog out channels start after analog input channels
                if (chan > cbNUM_ANALOG_CHANS && chan <= cbNUM_ANALOG_CHANS + AOUT_NUM_GAIN_CHANS) {
                    uint16_t aout_idx = chan - cbNUM_ANALOG_CHANS - 1;
                    if (waveformrep->trigNum < cbMAX_AOUT_TRIGGER) {
                        m_impl->device_config.waveform[aout_idx][waveformrep->trigNum] = *waveformrep;
                    }
                }
            }
            else if (header->type == cbPKTTYPE_TIMESYNCREP &&
                     header->dlen >= cbPKTDLEN_TIMESYNC) {
                // Four-timestamp clock probe.  Only our own request's reply counts (replies are
                // broadcast to every client); without TIME_VALID it is unusable, and a reply with
                // no device times at all is the echo of firmware that lacks TIMESYNC.
                cbPKT_TIMESYNC ts;
                std::memcpy(&ts, buff_bytes + offset, sizeof(ts));
                std::lock_guard<std::mutex> lock(m_impl->clock_probe_mutex);
                auto& pending = m_impl->pending_clock_probe;
                if (pending.active && pending.timesync && ts.id == pending.id &&
                    ts.t1_client_tx == pending.t1_echo) {
                    auto t1_local = pending.t1_local;
#ifdef __linux__
                    // Drain MSG_ERRQUEUE for kernel TX software timestamp (same CLOCK_REALTIME
                    // domain as RX t4), falling back to the sendto() midpoint if unavailable.
                    if (m_impl->use_so_timestamping && pending.has_tx_ts_id) {
                        for (;;) {
                            alignas(cmsghdr) char err_ctrl[256];
                            char err_data[64];
                            iovec err_iov{err_data, sizeof(err_data)};
                            msghdr err_msg{};
                            err_msg.msg_iov = &err_iov;
                            err_msg.msg_iovlen = 1;
                            err_msg.msg_control = err_ctrl;
                            err_msg.msg_controllen = sizeof(err_ctrl);
                            if (recvmsg(m_impl->socket, &err_msg, MSG_ERRQUEUE | MSG_DONTWAIT) < 0)
                                break;
                            timespec tx_sw{};
                            bool has_id = false;
                            uint32_t err_id = 0;
                            for (cmsghdr* c = CMSG_FIRSTHDR(&err_msg); c; c = CMSG_NXTHDR(&err_msg, c)) {
                                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPING) {
                                    scm_timestamping st{};
                                    std::memcpy(&st, CMSG_DATA(c), sizeof(st));
                                    tx_sw = st.ts[0];
                                } else if (c->cmsg_level == SOL_IP && c->cmsg_type == IP_RECVERR) {
                                    sock_extended_err serr{};
                                    std::memcpy(&serr, CMSG_DATA(c), sizeof(serr));
                                    if (serr.ee_origin == SO_EE_ORIGIN_TIMESTAMPING) {
                                        has_id = true;
                                        err_id = serr.ee_data;
                                    }
                                }
                            }
                            if (has_id && err_id == pending.tx_ts_id &&
                                (tx_sw.tv_sec != 0 || tx_sw.tv_nsec != 0)) {
                                if (auto st_t1 = realtimeToSteady(tx_sw))
                                    t1_local = *st_t1;
                            }
                        }
                    }
#endif
                    pending.active = false;
                    if (ts.flags & cbTIMESYNC_FLAG_TIME_VALID) {
                        m_impl->probe_kind = Impl::ProbeKind::TimeSync;
                        m_impl->timesync_unanswered = 0;
                        if (m_impl->phc_step_count && *m_impl->phc_step_count != ts.phc_step_count)
                            m_impl->clock_sync.reset();   // the device clock stepped
                        m_impl->phc_step_count = ts.phc_step_count;
                        m_impl->clock_sync.addFourTimestampSample(
                            t1_local, ts.t2_server_rx, ts.t3_server_tx,
                            m_impl->last_recv_timestamp);
                    } else if (m_impl->probe_kind == Impl::ProbeKind::Unknown &&
                               ts.t2_server_rx == 0 && ts.t3_server_tx == 0 &&
                               std::getenv("CBSDK_CLOCK_PROBE") == nullptr) {
                        m_impl->probe_kind = Impl::ProbeKind::NPlay;
                    }
                }
            }
            else if (header->type == cbPKTTYPE_NPLAYREP) {
                // Complete pending clock sync probe from nPlay echo (devices without
                // TIMESYNC).  The device time is header->time, the stale sample time
                // from the device's previous main loop iteration, plus a fixed allowance.
                std::lock_guard<std::mutex> lock(m_impl->clock_probe_mutex);
                // The device echoes the probe's .stime.  A reply carrying an earlier probe's stime
                // is a late answer to a probe that was superseded (replies queue behind
                // configuration traffic); pairing it with the newer probe's t1 shifts the offset
                // by half the probe interval, so drop it.  A zero stime (no echo) keeps the old rule.
                const auto echoed_stime = reinterpret_cast<const cbPKT_NPLAY*>(buff_bytes + offset)->stime;
                const bool stale_reply = echoed_stime != 0 &&
                                         echoed_stime < m_impl->pending_clock_probe.t1_echo;
                if (m_impl->pending_clock_probe.active && !m_impl->pending_clock_probe.timesync &&
                    !stale_reply) {
                    // 210 us: replayed over recorded probes against PTP ground truth with stock 7.8 Hub1 on Linux,
                    // this centred the estimate (-1 us at 256 channels, +17 us at 1 channel; 165 us read
                    // -56 / -38 us).  A Mac mini read -31..+46 us, depending on traffic and CPU load.
                    constexpr uint64_t STALENESS_CORRECTION_NS = 210000;
                    // header->time is zero while the device clock isn't running yet
                    // (e.g. nPlay before playback starts, proctime == 0). Such a probe
                    // yields offset ~= -host_clock, which poisons the estimate (the
                    // glitch filter then strips the later good probes as outliers).
                    // Skip it.
                    if (header->time != 0) {
                        const uint64_t device_time_ns =
                            deviceTimestampToNs(header->time, m_impl->timestamps_are_nanoseconds,
                                                m_impl->ts_convert_num, m_impl->ts_convert_den)
                            + STALENESS_CORRECTION_NS;
                        m_impl->clock_sync.addProbeSample(
                            m_impl->pending_clock_probe.t1_local,
                            device_time_ns,
                            m_impl->last_recv_timestamp);
                    }
                    m_impl->pending_clock_probe.active = false;
                }
            }

            std::lock_guard<std::mutex> lock(m_impl->pending_mutex);
            for (auto& pending : m_impl->pending_responses) {
                if (pending->received_count < pending->expected_count && pending->matcher(header)) {
                    std::lock_guard<std::mutex> resp_lock(pending->mutex);
                    pending->received_count++;
                    if (pending->received_count >= pending->expected_count) {
                        pending->cv.notify_all();
                    }
                }
            }
        }

        offset += packet_size;
    }

    // Feed the last data packet's timestamp for fallback clock sync. Convert
    // ticks->ns the same way the probe and data-delivery paths do: on non-Gemini
    // devices (e.g. nPlay) header->time is a sample count, not nanoseconds, so
    // passing it raw makes the fallback offset ~= -host_clock and poisons the
    // estimate. On Gemini (timestamps_are_nanoseconds) this is a no-op.
    if (last_data_time != 0) {
        last_data_time = deviceTimestampToNs(
            last_data_time, m_impl->timestamps_are_nanoseconds,
            m_impl->ts_convert_num, m_impl->ts_convert_den);
        m_impl->clock_sync.addDataPacketSample(
            last_data_time, m_impl->last_recv_timestamp);
    }
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Receive Thread and Callbacks
///////////////////////////////////////////////////////////////////////////////////////////////////

CallbackHandle DeviceSession::registerReceiveCallback(ReceiveCallback callback) {
    if (!m_impl || !callback) {
        return 0;  // Invalid
    }

    std::lock_guard<std::mutex> lock(m_impl->callback_mutex);
    CallbackHandle handle = m_impl->next_callback_handle++;
    m_impl->receive_callbacks.push_back({handle, std::move(callback)});
    m_impl->has_callbacks.store(true, std::memory_order_release);
    return handle;
}

CallbackHandle DeviceSession::registerDatagramCompleteCallback(DatagramCompleteCallback callback) {
    if (!m_impl || !callback) {
        return 0;  // Invalid
    }

    std::lock_guard<std::mutex> lock(m_impl->callback_mutex);
    CallbackHandle handle = m_impl->next_callback_handle++;
    m_impl->datagram_callbacks.push_back({handle, std::move(callback)});
    m_impl->has_callbacks.store(true, std::memory_order_release);
    return handle;
}

void DeviceSession::unregisterCallback(CallbackHandle handle) {
    if (!m_impl || handle == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(m_impl->callback_mutex);

    // Check receive callbacks
    auto& recv_cbs = m_impl->receive_callbacks;
    recv_cbs.erase(
        std::remove_if(recv_cbs.begin(), recv_cbs.end(),
            [handle](const Impl::CallbackRegistration& reg) {
                return reg.handle == handle;
            }),
        recv_cbs.end());

    // Check datagram callbacks
    auto& dg_cbs = m_impl->datagram_callbacks;
    dg_cbs.erase(
        std::remove_if(dg_cbs.begin(), dg_cbs.end(),
            [handle](const Impl::DatagramCallbackRegistration& reg) {
                return reg.handle == handle;
            }),
        dg_cbs.end());

    // Update fast-path flag
    m_impl->has_callbacks.store(
        !recv_cbs.empty() || !dg_cbs.empty(), std::memory_order_release);
}

Result<void> DeviceSession::startReceiveThread() {
    if (!m_impl) {
        return Result<void>::error("Device not initialized");
    }

    if (m_impl->receive_thread_running.load()) {
        return Result<void>::error("Receive thread already running");
    }

    m_impl->receive_thread_stop_requested.store(false);
    m_impl->receive_thread_running.store(true);

    m_impl->receive_thread = std::thread([this]() {
        // Packets are packed tightly and may be shorter than their cbproto
        // struct, but code that reads or writes this buffer (e.g.
        // updateConfigFromBuffer, translateDatagram, SPSCQueue::push) may touch
        // a full struct's worth of bytes at any packet offset. Padding by a
        // full datagram keeps those accesses in bounds no matter which packet
        // type is largest.
        uint8_t buffer[cbCER_UDP_SIZE_MAX * 2] = {};

        // Parse one datagram's packets and invoke callbacks.
        auto dispatch = [this](const uint8_t* data, size_t len) {
            size_t offset = 0;
            while (offset + cbPKT_HEADER_SIZE <= len) {
                const auto* pkt = reinterpret_cast<const cbPKT_GENERIC*>(data + offset);
                const size_t packet_size = cbPKT_HEADER_SIZE + (pkt->cbpkt_header.dlen * 4);

                // Verify complete packet
                if (offset + packet_size > len) {
                    break;  // Incomplete packet
                }

                // Invoke receive callbacks (skip mutex if no callbacks registered)
                if (m_impl->has_callbacks.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(m_impl->callback_mutex);
                    for (const auto& reg : m_impl->receive_callbacks) {
                        reg.callback(*pkt);
                    }
                }

                offset += packet_size;
            }

            // Invoke datagram complete callbacks (skip mutex if no callbacks registered)
            if (m_impl->has_callbacks.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(m_impl->callback_mutex);
                for (const auto& reg : m_impl->datagram_callbacks) {
                    reg.callback();
                }
            }
        };

        // Puts sample datagrams that the host delivered out of order back in
        // order before dispatch (see sample_reorder.h).  Held copies get the
        // same padding as `buffer`.
        SampleReorderBuffer reorder(m_impl->config.reorder_window, cbCER_UDP_SIZE_MAX);
        uint64_t reported_reorders = 0;
        std::chrono::steady_clock::time_point last_reorder_log{};

        while (!m_impl->receive_thread_stop_requested.load()) {
            // Receive packets (only fill the actual datagram portion, not the padding)
            auto result = receivePackets(buffer, cbCER_UDP_SIZE_MAX);

            if (result.isError()) {
                // TODO: Could invoke an error callback here
                continue;
            }

            const int bytes_received = result.value();
            if (bytes_received == 0) {
                // A blocking socket returns nothing only after its receive
                // timeout, i.e. the stream is idle: nothing more is coming for
                // a held datagram.  (Non-blocking returns nothing constantly.)
                if (!m_impl->config.non_blocking)
                    reorder.releaseAll(dispatch);
                // No data available - brief sleep to avoid busy-waiting
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                continue;
            }

            reorder.push(buffer, static_cast<size_t>(bytes_received), dispatch);

            // Report restorations the way packet loss is reported (rate-limited).
            if (reorder.reorderedCount() != reported_reorders) {
                const auto now = std::chrono::steady_clock::now();
                if (now - last_reorder_log >= std::chrono::seconds(1)) {
                    reported_reorders = reorder.reorderedCount();
                    last_reorder_log = now;
                    fprintf(stderr, "[cbdev] put %llu out-of-order sample datagrams back in order\n",
                            static_cast<unsigned long long>(reported_reorders));
                }
            }
        }

        if (std::getenv("CERELINK_REORDER_STATS")) {
            const auto& st = reorder.stats();
            fprintf(stderr,
                    "[cbdev] reorder stats (port %u): datagrams=%llu holds=%llu "
                    "(head=%llu count=%llu idle=%llu) head_wait_max=%u\n",
                    static_cast<unsigned>(m_impl->config.recv_port),
                    static_cast<unsigned long long>(st.datagrams),
                    static_cast<unsigned long long>(st.holds),
                    static_cast<unsigned long long>(st.released_by_head),
                    static_cast<unsigned long long>(st.released_by_count),
                    static_cast<unsigned long long>(st.released_by_idle),
                    static_cast<unsigned>(st.head_wait_max));
        }

        m_impl->receive_thread_running.store(false);
    });

    return Result<void>::ok();
}

void DeviceSession::stopReceiveThread() {
    if (m_impl) {
        m_impl->stopReceiveThreadInternal();
    }
}

bool DeviceSession::isReceiveThreadRunning() const {
    return m_impl && m_impl->receive_thread_running.load();
}


///////////////////////////////////////////////////////////////////////////////////////////////////
// Response Waiter (General Mechanism)
///////////////////////////////////////////////////////////////////////////////////////////////////

DeviceSession::ResponseWaiter::ResponseWaiter(std::unique_ptr<Impl> impl)
    : m_impl(std::move(impl)) {}

DeviceSession::ResponseWaiter::~ResponseWaiter() {
    if (m_impl && m_impl->session && m_impl->session->m_impl) {
        // Remove this waiter from the pending list
        std::lock_guard<std::mutex> lock(m_impl->session->m_impl->pending_mutex);
        auto& vec = m_impl->session->m_impl->pending_responses;
        vec.erase(std::remove(vec.begin(), vec.end(), m_impl->response), vec.end());
    }
    // unique_ptr automatically cleans up m_impl
}

DeviceSession::ResponseWaiter::ResponseWaiter(ResponseWaiter&&) noexcept = default;

DeviceSession::ResponseWaiter& DeviceSession::ResponseWaiter::operator=(ResponseWaiter&&) noexcept = default;

Result<void> DeviceSession::ResponseWaiter::wait(const std::chrono::milliseconds timeout) {
    if (!m_impl || !m_impl->response) {
        return Result<void>::error("Invalid response waiter");
    }

    auto& response = m_impl->response;
    std::unique_lock<std::mutex> lock(response->mutex);

    if (response->received_count >= response->expected_count) {
        return Result<void>::ok();  // Already received all expected packets
    }

    if (response->cv.wait_for(lock, timeout, [&response] {
        return response->received_count >= response->expected_count;
    })) {
        return Result<void>::ok();
    } else {
        return Result<void>::error("Response timeout");
    }
}

DeviceSession::ResponseWaiter DeviceSession::registerResponseWaiter(
    std::function<bool(const cbPKT_HEADER*)> matcher,
        const size_t count) {

    auto response = std::make_shared<Impl::PendingResponse>();
    response->matcher = std::move(matcher);
    response->expected_count = count;

    {
        std::lock_guard<std::mutex> lock(m_impl->pending_mutex);
        m_impl->pending_responses.push_back(response);
    }

    // Create ResponseWaiter::Impl and wrap in unique_ptr
    auto waiter_impl = std::make_unique<ResponseWaiter::Impl>(response, this);
    return ResponseWaiter(std::move(waiter_impl));
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Private Helper for Synchronous Operations
///////////////////////////////////////////////////////////////////////////////////////////////////

Result<void> DeviceSession::sendAndWait(
    const std::function<Result<void>()>& sender,
    std::function<bool(const cbPKT_HEADER*)> matcher,
    const std::chrono::milliseconds timeout,
    const size_t count) {

    // Register waiter BEFORE sending packet (avoids race condition)
    auto waiter = registerResponseWaiter(std::move(matcher), count);

    // Send the request
    auto result = sender();
    if (result.isError()) {
        return result;
    }

    // Wait for response
    return waiter.wait(timeout);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Utility Functions
///////////////////////////////////////////////////////////////////////////////////////////////////

const char* protocolVersionToString(ProtocolVersion version) {
    switch (version) {
        case ProtocolVersion::UNKNOWN:
            return "Unknown";
        case ProtocolVersion::PROTOCOL_311:
            return "Protocol 3.11 (32-bit timestamps, 8-bit packet types)";
        case ProtocolVersion::PROTOCOL_400:
            return "Protocol 4.0 (64-bit timestamps, 8-bit packet types)";
        case ProtocolVersion::PROTOCOL_410:
            return "Protocol 4.1 (64-bit timestamps, 16-bit packet types)";
        case ProtocolVersion::PROTOCOL_CURRENT:
            return "Protocol 4.2+ (current)";
        default:
            return "Invalid Protocol Version";
    }
}

const char* deviceTypeToString(DeviceType type) {
    switch (type) {
        case DeviceType::LEGACY_NSP:
            return "Legacy NSP";
        case DeviceType::NSP:
            return "Gemini NSP";
        case DeviceType::HUB1:
            return "Gemini Hub 1";
        case DeviceType::HUB2:
            return "Gemini Hub 2";
        case DeviceType::HUB3:
            return "Gemini Hub 3";
        case DeviceType::NPLAY:
            return "nPlayServer";
        case DeviceType::CUSTOM:
            return "Custom";
        default:
            return "Invalid Device Type";
    }
}

const char* channelTypeToString(ChannelType type) {
    switch (type) {
        case ChannelType::FRONTEND:
            return "Front-End Analog Input";
        case ChannelType::ANALOG_IN:
            return "Analog Input";
        case ChannelType::ANALOG_OUT:
            return "Analog Output";
        case ChannelType::AUDIO:
            return "Audio Output";
        case ChannelType::DIGITAL_IN:
            return "Digital Input";
        case ChannelType::SERIAL:
            return "Serial Input";
        case ChannelType::DIGITAL_OUT:
            return "Digital Output";
        default:
            return "Invalid Channel Type";
    }
}

const char* deviceRateToString(DeviceRate rate) {
    switch (rate) {
        case DeviceRate::NONE:
            return "None";
        case DeviceRate::SR_500:
            return "500 S/s";
        case DeviceRate::SR_1000:
            return "1000 S/s";
        case DeviceRate::SR_2000:
            return "2000 S/s";
        case DeviceRate::SR_10000:
            return "10000 S/s";
        case DeviceRate::SR_30000:
            return "30000 S/s";
        case DeviceRate::SR_RAW:
            return "Raw Stream";
        default:
            return "Invalid Device Rate";
    }
}

} // namespace cbdev